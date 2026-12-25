#include "quackapi_openapi.hpp"
#include "quackapi_answer.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"

#include "quackapi_arrow.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/variant.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/query_node/select_node.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_row_writer.hpp"
#include "quackapi_script.hpp"
#include "quackapi_state.hpp"
#include "quackapi_returns.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

#include <algorithm>

namespace duckdb {

namespace {

string JsonString(const string &s) {
	return "\"" + QuackapiJsonEscape(s) + "\"";
}

vector<string> SplitPath(const string &path) {
	vector<string> segments;
	string current;
	for (char c : path) {
		if (c == '/') {
			if (!current.empty()) {
				segments.push_back(current);
				current.clear();
			}
		} else {
			current += c;
		}
	}
	if (!current.empty()) {
		segments.push_back(current);
	}
	return segments;
}

//! Extract path parameter names from :name / {name} segments.
vector<string> PathParamNames(const string &pattern) {
	vector<string> names;
	for (auto &ps : SplitPath(pattern)) {
		string name;
		bool rest;
		if (QuackapiPathCapture(ps, name, rest)) {
			names.push_back(name);
		}
	}
	return names;
}

//! Convert /items/:id → /items/{id} for OpenAPI paths.
string OasPath(const string &pattern) {
	auto segments = SplitPath(pattern);
	string out;
	if (pattern.empty() || pattern[0] != '/') {
		out = "/";
	}
	for (auto &ps : segments) {
		out += "/";
		string name;
		bool rest;
		out += QuackapiPathCapture(ps, name, rest) ? "{" + name + "}" : ps;
	}
	if (out.empty()) {
		out = "/";
	}
	return out;
}

bool IsClaimsParamName(const string &param_name) {
	return StringUtil::StartsWith(StringUtil::Lower(param_name), "claims_") && param_name.size() > 7;
}

bool ListContains(const vector<string> &list, const string &name) {
	for (auto &s : list) {
		if (StringUtil::Lower(s) == StringUtil::Lower(name)) {
			return true;
		}
	}
	return false;
}

//! The same schema, for a value that can also be null: {"type":["integer","null"]}. OpenAPI 3.1 has JSON Schema's null
//! type in place of the `nullable` keyword of 3.0.
string OrNull(const string &schema) {
	const string single_type = "{\"type\":\"";
	if (schema == "{}") {
		return schema; // Any value, null included.
	}
	const string choice = "{\"type\":\"string\",\"enum\":[";
	if (StringUtil::StartsWith(schema, choice)) {
		return "{\"type\":[\"string\",\"null\"],\"enum\":[null," + schema.substr(choice.size());
	}
	const auto end = schema.find('"', single_type.size());
	if (!StringUtil::StartsWith(schema, single_type)) {
		return "{\"anyOf\":[" + schema + ",{\"type\":\"null\"}]}";
	}
	const auto type = schema.substr(single_type.size(), end - single_type.size());
	return "{\"type\":[\"" + type + "\",\"null\"]" + schema.substr(end + 1);
}

//! DuckDB LogicalType → OpenAPI 3.1 schema fragment (JSON object body). What is inside a list, a struct or a map can be
//! null, in an answer and in a request: DuckDB has no type that says otherwise.
string DuckTypeToOas(const LogicalType &type, bool null_inside = true) {
	auto inside = [null_inside](const LogicalType &child) {
		auto schema = DuckTypeToOas(child);
		return null_inside ? OrNull(schema) : schema;
	};
	if (type.IsJSONType()) {
		// A JSON column is embedded as it is, so it can be any JSON value.
		return "{}";
	}
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return "{\"type\":\"boolean\"}";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
		return "{\"type\":\"integer\"}";
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::BIGINT:
		return "{\"type\":\"integer\",\"format\":\"int64\"}";
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::BIGNUM:
		return "{\"type\":\"integer\"}";
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return "{\"type\":\"number\",\"format\":\"double\"}";
	case LogicalTypeId::DECIMAL:
		return "{\"type\":\"number\"}";
	case LogicalTypeId::DATE:
		return "{\"type\":\"string\",\"format\":\"date\"}";
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
		return "{\"type\":\"string\",\"format\":\"time\"}";
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return "{\"type\":\"string\",\"format\":\"date-time\"}";
	case LogicalTypeId::ENUM: {
		string values;
		for (idx_t i = 0; i < EnumType::GetSize(type); i++) {
			values += (i > 0 ? "," : "") + JsonString(EnumType::GetString(type, i).GetString());
		}
		return "{\"type\":\"string\",\"enum\":[" + values + "]}";
	}
	case LogicalTypeId::LIST:
		return "{\"type\":\"array\",\"items\":" + inside(ListType::GetChildType(type)) + "}";
	case LogicalTypeId::ARRAY: {
		const auto size = std::to_string(ArrayType::GetSize(type));
		return "{\"type\":\"array\",\"items\":" + inside(ArrayType::GetChildType(type)) + ",\"minItems\":" + size +
		       ",\"maxItems\":" + size + "}";
	}
	case LogicalTypeId::TUPLE: {
		string items;
		for (auto &child : StructType::GetChildTypes(type)) {
			items += (items.empty() ? "" : ",") + inside(child.second);
		}
		return "{\"type\":\"array\",\"prefixItems\":[" + items + "]}";
	}
	case LogicalTypeId::STRUCT: {
		auto &children = StructType::GetChildTypes(type);
		string properties = "{";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				properties += ",";
			}
			properties += JsonString(children[i].first.GetIdentifierName()) + ":" + inside(children[i].second);
		}
		return "{\"type\":\"object\",\"properties\":" + properties + "}}";
	}
	case LogicalTypeId::MAP:
		return "{\"type\":\"object\",\"additionalProperties\":" + inside(MapType::ValueType(type)) + "}";
	case LogicalTypeId::UNION:
	case LogicalTypeId::VARIANT:
		// A UNION is sent as its current member's value. VARIANT accepts any JSON value: object, array, scalar, or
		// null.
		return "{}";
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
		return "{\"type\":\"string\"}";
	case LogicalTypeId::UUID:
		return "{\"type\":\"string\",\"format\":\"uuid\"}";
	case LogicalTypeId::BIT:
	default: {
		// JSON extension type and other aliases fall through as string/object-ish.
		auto name = StringUtil::Lower(type.ToString());
		if (name == "json" || StringUtil::StartsWith(name, "struct") || StringUtil::StartsWith(name, "map")) {
			return "{\"type\":\"object\"}";
		}
		return "{\"type\":\"string\"}";
	}
	}
}

string ParamTypeToOas(const LogicalType &type) {
	// Path/query params are always strings on the wire; surface concrete types when known.
	if (type.id() == LogicalTypeId::UNKNOWN || type.id() == LogicalTypeId::VARCHAR) {
		return "{\"type\":\"string\"}";
	}
	return DuckTypeToOas(type);
}

//! {"type":"object","properties":{...}} for the columns or body fields of a table route.
string TableFieldsToOas(const vector<QuackapiTableField> &fields, bool is_body) {
	string properties, required;
	for (auto &field : fields) {
		auto schema = DuckTypeToOas(field.type);
		if (field.nullable) {
			schema = OrNull(schema);
		}
		if (!field.description.empty()) {
			schema.pop_back();
			schema += string(schema.size() > 1 ? "," : "") + "\"description\":" + JsonString(field.description) + "}";
		}
		properties += (properties.empty() ? "" : ",") + JsonString(field.name) + ":" + schema;
		if (field.required) {
			required += (required.empty() ? "" : ",") + JsonString(field.name);
		}
	}
	return "{\"type\":\"object\",\"properties\":{" + properties + "}" +
	       (required.empty() ? "" : ",\"required\":[" + required + "]") +
	       (is_body ? ",\"additionalProperties\":false}" : "}");
}

constexpr const char *DETAIL_SCHEMA = R"({"type":"object","properties":{"detail":{"type":"string"}}})";
constexpr const char *VALIDATION_SCHEMA =
    R"({"type":"object","properties":{"detail":{"type":"array","items":{"type":"object"}}}})";
constexpr const char *PROBLEM_REFERENCE = R"({"$ref":"#/components/schemas/Problem"})";

//! What an operation can answer, one entry per status.
class OasResponses {
public:
	//! Without a media type the answer has no body. Two answers can share a status: their descriptions are joined, and
	//! either body is allowed.
	void Add(const string &status, const string &description, const string &media_type = string(),
	         const string &schema = string()) {
		auto entry = std::find_if(entries.begin(), entries.end(), [&](const Entry &e) { return e.status == status; });
		if (entry == entries.end()) {
			entries.push_back({status, description, {}});
			entry = entries.end() - 1;
		} else {
			entry->description += ", or: " + description;
		}
		if (media_type.empty()) {
			return;
		}
		for (auto &body : entry->bodies) {
			if (body.first == media_type) {
				if (body.second != schema) {
					body.second = "{\"anyOf\":[" + body.second + "," + schema + "]}";
				}
				return;
			}
		}
		entry->bodies.emplace_back(media_type, schema);
	}

	string Json() const {
		string result;
		for (auto &entry : entries) {
			string content;
			for (auto &body : entry.bodies) {
				content += (content.empty() ? "" : ",") + JsonString(body.first) + ":{\"schema\":" + body.second + "}";
			}
			result += (result.empty() ? "" : ",") + JsonString(entry.status) +
			          ":{\"description\":" + JsonString(entry.description) +
			          (content.empty() ? "" : ",\"content\":{" + content + "}") + "}";
		}
		return "{" + result + "}";
	}

private:
	struct Entry {
		string status;
		string description;
		vector<std::pair<string, string>> bodies;
	};
	vector<Entry> entries;
};

//! What BODY TYPE describes. Any value, when a type that it names was dropped.
string BodyTypeToOas(Connection &con, const string &body_type) {
	try {
		const auto sql_type = QuackapiBodySqlType(con, body_type);
		LogicalType type;
		con.context->RunFunctionInTransaction([&]() { type = TransformStringToLogicalType(sql_type, *con.context); });
		// A field of the body itself has to have a value.
		return DuckTypeToOas(type, false);
	} catch (std::exception &) {
		return "{}";
	}
}

bool IsVariantParam(const QuackapiParamSpec &spec) {
	return StringUtil::CIEquals(spec.type_name, "VARIANT");
}

bool HasNumericParamBounds(const QuackapiParamSpec &spec) {
	return spec.has_ge || spec.has_gt || spec.has_le || spec.has_lt;
}

string VariantDefaultJson(const QuackapiParamSpec &spec) {
	if (!spec.has_default) {
		return string();
	}
	if (spec.default_is_null) {
		return "null";
	}
	auto variant = spec.default_variant.DefaultTryCastAs(LogicalType::VARIANT());
	if (!variant) {
		return string();
	}
	auto value = VariantValue::GetValue(*variant);
	switch (value.type().id()) {
	case LogicalTypeId::VARCHAR:
		return JsonString(value.GetValue<string>());
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL: {
		auto text = StringUtil::Lower(value.ToString());
		return text == "nan" || text == "inf" || text == "-inf" ? string() : text;
	}
	default:
		// Don't misrepresent non-scalar defaults as JSON text.
		return string();
	}
}

void AppendOasProperty(string &schema, const string &name, const string &json_value) {
	if (schema.size() > 1) {
		schema += ",";
	}
	schema += JsonString(name) + ":" + json_value;
}

//! DESCRIPTION, EXAMPLE and DEPRECATED of a PARAM, as members after another one.
string ParamNotes(const QuackapiParamSpec *spec, string description) {
	string notes;
	if (spec && !spec->description.empty()) {
		description = spec->description + (description.empty() ? "" : " " + description);
	}
	if (!description.empty()) {
		notes += ",\"description\":" + JsonString(description);
	}
	if (spec && !spec->example.empty()) {
		// A number, a boolean or an object when it reads as one, unless the parameter is text.
		const bool text = spec->type.id() == LogicalTypeId::VARCHAR;
		notes += ",\"example\":" + (!text && QuackapiIsJson(spec->example) ? spec->example : JsonString(spec->example));
	}
	if (spec && spec->deprecated) {
		notes += ",\"deprecated\":true";
	}
	return notes;
}

} // namespace

static constexpr const char *PROBLEM_SCHEMA =
    "{\"type\":\"object\",\"description\":\"Problem details (RFC 9457)\",\"required\":[\"type\",\"title\",\"status\"],"
    "\"properties\":{\"type\":{\"type\":\"string\",\"format\":\"uri-reference\"},\"title\":{\"type\":\"string\"},"
    "\"status\":{\"type\":\"integer\"},\"detail\":{\"type\":\"string\"},"
    "\"instance\":{\"type\":\"string\",\"format\":\"uri-reference\"},"
    "\"errors\":{\"type\":\"array\",\"items\":{\"type\":\"object\"}}}}";
//! What a route with ASYNC answers, and GET /jobs/<id> for as long as the job is queued or running.
static const char *const JOB_ACCEPTED_SCHEMA =
    R"({"type":"object","properties":{"job_id":{"type":"string"},"status":{"type":"string"},"status_url":{"type":"string"}}})";

//! GET /jobs/{job_id} and GET /jobs/{job_id}/result, which exist once a route has ASYNC. `security` lists the schemes
//! of those routes; a job answers to the one of its route.
static void AppendJobPaths(string &paths, const string &security) {
	static const char *const PARAMETER =
	    R"("parameters":[{"name":"job_id","in":"path","required":true,"schema":{"type":"string"}}])";
	const auto not_found = string(R"(,"404":{"description":"No such job, or another caller's",)") +
	                       R"("content":{"application/json":{"schema":)" + DETAIL_SCHEMA + "}}}";
	paths += paths.size() > 1 ? "," : "";
	paths +=
	    string(R"("/jobs/{job_id}":{"get":{"operationId":"job_status","summary":"How a background job is doing",)") +
	    PARAMETER +
	    R"(,"responses":{"200":{"description":"The job","content":{"application/json":{"schema":)"
	    R"({"type":"object","properties":{"job_id":{"type":"string"},"route":{"type":"string"},)"
	    R"("status":{"type":"string","enum":["queued","running","done","failed"]},"attempts":{"type":"integer"},)"
	    R"("created_at":{"type":"string","format":"date-time"},"finished_at":{"type":["string","null"],"format":"date-time"},"status_url":{"type":"string"},)"
	    R"("error":{"type":"string"},"response_status":{"type":"integer"},"result_url":{"type":"string"},)"
	    R"("result":{}}}}}})" +
	    not_found + "},\"security\":" + security + "}}";
	paths +=
	    string(
	        R"(,"/jobs/{job_id}/result":{"get":{"operationId":"job_result","summary":"The answer of a background job",)") +
	    PARAMETER + R"(,"responses":{"200":{"description":"The route's own answer, with its own status"},)" +
	    R"("202":{"description":"Not finished; try again after Retry-After seconds","content":{"application/json":{"schema":)" +
	    JOB_ACCEPTED_SCHEMA + "}}}" + not_found + "},\"security\":" + security + "}}";
}

string BuildOpenApiDocument(DatabaseInstance &db, const QuackapiApiInfo &info) {
	vector<QuackapiRoute> shown;
	for (auto &route : QuackapiState::Get(db).SnapshotRoutes()) {
		if (!route.docs.hidden) {
			shown.push_back(route);
		}
	}
	return BuildOpenApiDocument(db, shown, info);
}

string BuildOpenApiDocument(DatabaseInstance &db, const vector<QuackapiRoute> &routes, const QuackapiApiInfo &info) {
	auto auths = QuackapiState::Get(db).SnapshotAuths();

	// path → method_lc → operation JSON object
	// Use ordered vectors for stable output.
	struct OpEntry {
		string oas_path;
		string method_lc;
		string operation_json;
	};
	vector<OpEntry> ops;

	Connection shared_con(db);
	// Routes whose tables are in each tenant's database are described from one of those.
	Connection tenant_con(db);
	QuackapiEnterTenant(tenant_con, QuackapiExampleTenantDatabase(db));

	for (auto &route : routes) {
		auto &con = QuackapiAuthHasTenants(db, route.require_auth) ? tenant_con : shared_con;
		QuackapiTableDescription table;
		if (route.table_api) {
			try {
				table = QuackapiDescribeTableRoute(con, *route.table_api);
			} catch (std::exception &) {
				// The table was dropped. Its routes answer with an error; the rest of the document stands.
			}
		}
		vector<string> col_names;
		vector<LogicalType> col_types;
		case_insensitive_map_t<LogicalType> expected_types;
		vector<string> named_params;

		// An exec route (`AS $sql`) documents its one parameter; its response
		// columns depend on the request, so it advertises none.
		string exec_param;
		const bool exec_route = QuackapiExecRouteParam(route.handler_sql, exec_param);
		if (route.body_arrow) {
			QuackapiSetRequestBody(con, route, nullptr);
		}
		const bool script = QuackapiScript::Is(route.handler_sql);
		if (script) {
			try {
				auto description = QuackapiDescribeScript(con, QuackapiScript::Parse(route.handler_sql),
				                                          QuackapiDeclaredParams(con, route));
				col_names = std::move(description.names);
				col_types = std::move(description.types);
				expected_types = std::move(description.expected_types);
				for (auto &entry : description.named_parameters) {
					named_params.push_back(entry.first.GetIdentifierName());
				}
			} catch (std::exception &) {
				// Like a statement that no longer plans: the route stays in the document without its columns.
			}
		}
		auto prepared =
		    script ? nullptr : con.Prepare(exec_route ? "SELECT $" + exec_param + "::VARCHAR" : route.handler_sql);
		if (prepared && !prepared->HasError()) {
			if (!exec_route) {
				try {
					auto columns = QuackapiDescribeAnswer(con, route, *prepared);
					col_names = std::move(columns.names);
					col_types = std::move(columns.types);
				} catch (std::exception &) {
					// A type that BODY TYPE names was dropped. The route stays in the document without its columns.
				}
			}
			expected_types = prepared->GetExpectedParameterTypes();
			for (auto &entry : prepared->GetNamedParameterMap()) {
				auto &name = entry.first.GetIdentifierName();
				// The parameters of a generated write are its body fields.
				if (!route.table_api || route.table_api->operation == QuackapiTableOperation::LIST) {
					named_params.push_back(name);
				}
			}
		}

		// Document parameters in the order the route declares them, then in the order its SQL uses them.
		auto position = [&](const string &name) {
			for (idx_t i = 0; i < route.params.size(); i++) {
				if (StringUtil::CIEquals(route.params[i].name, name)) {
					return std::make_pair(i, idx_t(0));
				}
			}
			return std::make_pair(idx_t(route.params.size()), idx_t(route.handler_sql.find("$" + name)));
		};
		std::sort(named_params.begin(), named_params.end(),
		          [&](const string &left, const string &right) { return position(left) < position(right); });

		// DuckDB can defer binding a parameterized SELECT and report a placeholder
		// column named "unknown". Recover explicit SELECT aliases from the AST.
		if (!exec_route && !script && col_names.size() == 1 && col_names[0] == "unknown") {
			try {
				auto parser = Parser::GetBuiltinParser();
				parser.ParseQuery(route.handler_sql);
				if (parser.statements.size() == 1 && parser.statements[0]->type == StatementType::SELECT_STATEMENT) {
					auto &statement = parser.statements[0]->Cast<SelectStatement>();
					if (statement.node && statement.node->type == QueryNodeType::SELECT_NODE) {
						auto &select = statement.node->Cast<SelectNode>();
						if (select.select_list.size() == 1 && select.select_list[0]->HasAlias()) {
							col_names[0] = select.select_list[0]->GetAlias().GetIdentifierName();
						}
					}
				}
			} catch (...) {
				// Leave the planner's metadata unchanged when the SQL is not a simple SELECT.
			}
		}

		if (!route.returns.empty()) {
			// What the author promised, also where the columns depend on the request.
			col_names.clear();
			col_types.clear();
			for (auto &column : route.returns) {
				col_names.push_back(column.name);
				col_types.push_back(column.type);
			}
		}

		auto path_params = PathParamNames(route.pattern);
		auto oas_path = OasPath(route.pattern);
		// Filter special response columns from response schema mode.
		vector<string> data_col_names;
		for (auto &n : col_names) {
			if (QuackapiControlColumns::IsControl(n)) {
				continue;
			}
			data_col_names.push_back(n);
		}
		auto mode = ResponseModeFor(data_col_names);

		// Build param-spec lookup for header/cookie sources.
		auto FindSpec = [&](const string &n) -> const QuackapiParamSpec * {
			for (auto &s : route.params) {
				if (StringUtil::Lower(s.name) == StringUtil::Lower(n)) {
					return &s;
				}
			}
			return nullptr;
		};
		auto WireName = [&](const QuackapiParamSpec &s) -> string {
			if (!s.external_name.empty()) {
				return s.external_name;
			}
			if (s.source == QuackapiParamSource::HEADER) {
				string out = s.name;
				for (char &c : out) {
					if (c == '_') {
						c = '-';
					}
				}
				return out;
			}
			return s.name;
		};

		std::function<string(LogicalType, const QuackapiParamSpec *, bool)> ParamSchema;
		ParamSchema = [&](LogicalType ptype, const QuackapiParamSpec *spec, bool text_wire) -> string {
			ptype = QuackapiParamType(spec, ptype);
			if (spec && QuackapiIsUpload(*spec)) {
				string file = "{\"type\":\"string\",\"format\":\"binary\"}";
				if (ptype.id() != LogicalTypeId::LIST) {
					return file;
				}
				auto schema = "{\"type\":\"array\",\"items\":" + file;
				if (spec->has_min_items) {
					AppendOasProperty(schema, "minItems", std::to_string(spec->min_items));
				}
				if (spec->has_max_items) {
					AppendOasProperty(schema, "maxItems", std::to_string(spec->max_items));
				}
				return schema + "}";
			}
			if (spec && ptype.id() == LogicalTypeId::LIST) {
				// The constraints apply to each value of the list.
				QuackapiParamSpec element = *spec;
				element.has_default = false;
				element.type_name.clear();
				auto schema =
				    "{\"type\":\"array\",\"items\":" + ParamSchema(ListType::GetChildType(ptype), &element, text_wire);
				auto value = Value(spec->default_raw).DefaultTryCastAs(ptype);
				if (spec->default_is_null) {
					AppendOasProperty(schema, "default", "null");
				} else if (spec->has_default && value) {
					AppendOasProperty(schema, "default", QuackapiValueToJson(*value));
				}
				if (spec->has_min_items) {
					AppendOasProperty(schema, "minItems", std::to_string(spec->min_items));
				}
				if (spec->has_max_items) {
					AppendOasProperty(schema, "maxItems", std::to_string(spec->max_items));
				}
				schema += "}";
				return spec->default_is_null ? OrNull(schema) : schema;
			}
			const bool impossible_text_numeric_variant =
			    text_wire && ptype.id() == LogicalTypeId::VARIANT && spec && HasNumericParamBounds(*spec);
			const bool impossible_body_variant = !text_wire && ptype.id() == LogicalTypeId::VARIANT && spec &&
			                                     HasNumericParamBounds(*spec) &&
			                                     (spec->has_min_length || spec->has_max_length);
			const bool numeric_body_variant = !text_wire && ptype.id() == LogicalTypeId::VARIANT && spec &&
			                                  HasNumericParamBounds(*spec) && !impossible_body_variant;
			const bool string_body_variant = !text_wire && ptype.id() == LogicalTypeId::VARIANT && spec &&
			                                 !HasNumericParamBounds(*spec) &&
			                                 (spec->has_min_length || spec->has_max_length);
			auto schema = impossible_text_numeric_variant                     ? string("{\"not\":{}}")
			              : impossible_body_variant                           ? string("{\"not\":{}}")
			              : numeric_body_variant                              ? string("{\"type\":\"number\"}")
			              : string_body_variant                               ? string("{\"type\":\"string\"}")
			              : text_wire && ptype.id() == LogicalTypeId::VARIANT ? string("{\"type\":\"string\"}")
			                                                                  : ParamTypeToOas(ptype);
			if (!spec || schema.empty() || schema.back() != '}')
				return schema;
			schema.pop_back();
			if (!impossible_text_numeric_variant && !impossible_body_variant) {
				if (spec->has_ge)
					AppendOasProperty(schema, "minimum", spec->ge.ToString());
				if (spec->has_gt)
					AppendOasProperty(schema, "exclusiveMinimum", spec->gt.ToString());
				if (spec->has_le)
					AppendOasProperty(schema, "maximum", spec->le.ToString());
				if (spec->has_lt)
					AppendOasProperty(schema, "exclusiveMaximum", spec->lt.ToString());
				if (spec->has_min_length)
					AppendOasProperty(schema, "minLength", std::to_string(spec->min_length));
				if (spec->has_max_length)
					AppendOasProperty(schema, "maxLength", std::to_string(spec->max_length));
				if (spec->has_multiple_of)
					AppendOasProperty(schema, "multipleOf", spec->multiple_of.ToString());
				if (!spec->pattern.empty())
					AppendOasProperty(schema, "pattern", JsonString(spec->pattern));
			}
			if (spec->has_default) {
				if (spec->default_is_null) {
					schema = OrNull(schema + "}");
					schema.pop_back();
				}
				if (ptype.id() == LogicalTypeId::VARIANT) {
					auto value = VariantDefaultJson(*spec);
					if (text_wire && !spec->default_is_null && !value.empty() && value[0] != '"') {
						value = JsonString(value); // Outside a body every value is text.
					}
					if (!value.empty())
						AppendOasProperty(schema, "default", value);
				} else if (spec->default_is_null)
					AppendOasProperty(schema, "default", "null");
				else if (ptype.id() == LogicalTypeId::VARCHAR)
					AppendOasProperty(schema, "default", JsonString(spec->default_raw));
				else {
					auto cast = Value(spec->default_raw).DefaultTryCastAs(ptype);
					if (cast) {
						// Quoted unless the type is a JSON number, boolean or container. NaN and the infinities have
						// no JSON form and come back as null, which is not this parameter's default.
						auto value = QuackapiValueToJson(*cast);
						if (value != "null")
							AppendOasProperty(schema, "default", value);
					}
				}
			}
			return schema + "}";
		};
		const bool body_capable = route.method == "POST" || route.method == "PUT" || route.method == "PATCH";
		auto HasVariantBodyAlternative = [&](const QuackapiParamSpec *spec) {
			return body_capable && spec && IsVariantParam(*spec) && spec->source != QuackapiParamSource::HEADER &&
			       spec->source != QuackapiParamSource::COOKIE && !ListContains(path_params, spec->name) &&
			       spec->external_name.empty() && ListContains(named_params, spec->name);
		};

		// A field of the body rather than a query parameter: an undeclared name on a method with a body, unless the
		// body is described by something that leaves it out: a declaration, or the VARIANT parameters.
		const bool described_body =
		    !route.body_schema.empty() || !route.body_type.empty() ||
		    std::any_of(route.params.begin(), route.params.end(),
		                [&](const QuackapiParamSpec &spec) { return HasVariantBodyAlternative(&spec); });
		auto IsBodyField = [&](const string &n) {
			if (!body_capable || route.body_blob || StringUtil::CIEquals(n, "body") || ListContains(path_params, n)) {
				return false;
			}
			auto spec = FindSpec(n);
			if (spec && QuackapiIsUpload(*spec)) {
				return true;
			}
			if (spec && (spec->source == QuackapiParamSource::HEADER || spec->source == QuackapiParamSource::COOKIE ||
			             !spec->external_name.empty() || HasVariantBodyAlternative(spec))) {
				return false;
			}
			auto key = JsonString(n);
			return !described_body || StringUtil::Contains(route.body_schema, key) ||
			       StringUtil::Contains(route.body_type, key);
		};
		vector<string> body_fields;

		// parameters: path + header + cookie + query
		string params_json = "[";
		bool first_param = true;
		for (auto &n : path_params) {
			if (!first_param) {
				params_json += ",";
			}
			first_param = false;
			LogicalType ptype = LogicalType::VARCHAR;
			auto tit = expected_types.find(n);
			if (tit != expected_types.end()) {
				ptype = tit->second;
			}
			params_json += "{\"name\":" + JsonString(n) + ",\"in\":\"path\",\"required\":true" +
			               ParamNotes(FindSpec(n), string()) + ",\"schema\":" + ParamSchema(ptype, FindSpec(n), true) +
			               "}";
		}
		for (auto &n : named_params) {
			if (route.body_blob && StringUtil::CIEquals(n, "body")) {
				continue;
			}
			if (IsClaimsParamName(n) || ListContains(path_params, n) || n == "request_id" || n == "trace_id" ||
			    n == "span_id" || (!route.page_keys.empty() && QuackapiIsPageKeyParameter(n))) {
				continue;
			}
			if (body_capable && StringUtil::CIEquals(n, "body")) {
				continue;
			}
			auto shown = FindSpec(n);
			if (shown && shown->hidden) {
				continue;
			}
			if (IsBodyField(n)) {
				body_fields.push_back(n);
				continue;
			}
			if (!first_param) {
				params_json += ",";
			}
			first_param = false;
			LogicalType ptype = LogicalType::VARCHAR;
			auto tit = expected_types.find(n);
			if (tit != expected_types.end()) {
				ptype = tit->second;
			}
			const QuackapiParamSpec *spec = FindSpec(n);
			const bool variant_body_alternative = HasVariantBodyAlternative(spec);
			string in_loc = "query";
			string oas_name = n;
			bool required = true;
			if (spec) {
				if (!spec->external_name.empty())
					oas_name = WireName(*spec);
				if (spec->source == QuackapiParamSource::HEADER) {
					in_loc = "header";
					oas_name = WireName(*spec);
				} else if (spec->source == QuackapiParamSource::COOKIE) {
					in_loc = "cookie";
					oas_name = WireName(*spec);
				}
				if (spec->has_default) {
					required = false;
				}
			}
			if (variant_body_alternative) {
				required = false;
			}
			string input_description;
			if (!route.page_keys.empty() && n == "limit") {
				input_description = "Rows per page";
			} else if (!route.page_keys.empty() && n == "after") {
				input_description = "Where the page starts: the value in the Link header of the page before it";
			}
			if (variant_body_alternative) {
				if (HasNumericParamBounds(*spec)) {
					input_description =
					    "Text input cannot satisfy numeric VARIANT bounds; supply a JSON number in the request body.";
				} else if (spec->has_default) {
					input_description =
					    "May be supplied as a text parameter or JSON body value; the parameter value takes precedence.";
				} else {
					input_description = "Supply this value as a parameter or in the JSON body; at least one is "
					                    "required, and the parameter takes precedence.";
				}
			}
			params_json += "{\"name\":" + JsonString(oas_name) + ",\"in\":" + JsonString(in_loc) +
			               ",\"required\":" + (required ? "true" : "false") + ParamNotes(spec, input_description) +
			               ",\"schema\":" + ParamSchema(ptype, spec, true) + "}";
		}
		for (auto &field : table.query) {
			params_json += string(first_param ? "" : ",") + "{\"name\":" + JsonString(field.name) +
			               ",\"in\":\"query\",\"required\":false,\"description\":" + JsonString(field.description) +
			               ",\"schema\":" + DuckTypeToOas(field.type) + "}";
			first_param = false;
		}
		params_json += "]";

		// BODY TYPE is DuckDB's native json_transform structure. Project its
		// STRUCT/LIST/scalar shape and retain the exact declaration for
		// DuckDB-aware clients.
		string request_body_json;
		if (route.body_blob) {
			request_body_json =
			    "\"requestBody\":{\"required\":true,\"content\":{\"application/octet-stream\":{\"schema\":"
			    "{\"type\":\"string\",\"format\":\"binary\"}}}},";
		}
		if (route.body_arrow) {
			auto description = "The rows as an Arrow IPC stream or file" +
			                   (route.body_columns.empty() ? string() : ", with the columns " + route.body_columns);
			request_body_json = "\"requestBody\":{\"required\":true,\"description\":" + JsonString(description) +
			                    ",\"content\":{" + JsonString(QUACKAPI_ARROW_STREAM_TYPE) +
			                    ":{\"schema\":{\"type\":\"string\",\"format\":\"binary\"}}}},";
		}
		string variant_body_overlay;
		vector<string> variant_body_required_props;
		bool has_required_variant_input = false;
		if (body_capable && !route.body_blob && !route.body_arrow) {
			string properties = "{";
			bool first_property = true;
			for (const auto &spec : route.params) {
				if (!HasVariantBodyAlternative(&spec)) {
					continue;
				}
				if (!spec.has_default) {
					has_required_variant_input = true;
				}
				if (!first_property)
					properties += ",";
				first_property = false;
				properties += JsonString(spec.name) + ":" + ParamSchema(LogicalType::VARIANT(), &spec, false);
				if (!spec.has_default && HasNumericParamBounds(spec)) {
					variant_body_required_props.push_back(spec.name);
				}
			}
			if (!first_property) {
				variant_body_overlay = "{\"type\":\"object\",\"properties\":" + properties + "}}";
				if (!variant_body_required_props.empty()) {
					variant_body_overlay.pop_back();
					variant_body_overlay += ",\"required\":[";
					for (idx_t i = 0; i < variant_body_required_props.size(); i++) {
						if (i)
							variant_body_overlay += ",";
						variant_body_overlay += JsonString(variant_body_required_props[i]);
					}
					variant_body_overlay += "]}";
				}
			}
		}
		if (!route.body_schema.empty() || !route.body_type.empty() || !variant_body_overlay.empty()) {
			string body_schema;
			const auto type_schema = route.body_type.empty() ? string() : BodyTypeToOas(con, route.body_type);
			const bool has_declared_body_schema = !route.body_schema.empty() || !route.body_type.empty();
			if (!has_declared_body_schema) {
				body_schema = variant_body_overlay;
			} else if (!route.body_schema.empty() && !route.body_type.empty()) {
				body_schema = "{\"allOf\":[" + route.body_schema + "," + type_schema +
				              "],\"x-duckdb-json-transform\":" + JsonString(route.body_type) + "}";
			} else if (!route.body_schema.empty()) {
				body_schema = route.body_schema;
			} else {
				body_schema = type_schema;
				body_schema.pop_back();
				AppendOasProperty(body_schema, "x-duckdb-json-transform", JsonString(route.body_type));
				body_schema += "}";
			}
			if (has_declared_body_schema && !variant_body_overlay.empty()) {
				body_schema = body_schema.empty() ? variant_body_overlay
				                                  : "{\"allOf\":[" + body_schema + "," + variant_body_overlay + "]}";
			}
			const bool variant_body_required = !variant_body_required_props.empty();
			const bool body_required = has_declared_body_schema || variant_body_required;
			string body_description;
			if (!variant_body_overlay.empty() && variant_body_required) {
				body_description = "A JSON body is required for numeric-constrained VARIANT parameters.";
			} else if (!variant_body_overlay.empty() && has_required_variant_input) {
				body_description =
				    "VARIANT values may also be supplied as text parameters; at least one required value must be "
				    "present. Text parameters take precedence when both locations provide a value.";
			} else if (!variant_body_overlay.empty()) {
				body_description =
				    "VARIANT values may be supplied as text parameters or JSON body values; defaults apply when "
				    "omitted, and text parameters take precedence when both locations provide a value.";
			}
			request_body_json =
			    "\"requestBody\":{\"required\":" + string(body_required ? "true" : "false") +
			    (body_description.empty() ? string() : ",\"description\":" + JsonString(body_description)) +
			    ",\"content\":{\"application/json\":{\"schema\":" + body_schema + "}}},";
		}

		if (!table.body.empty()) {
			request_body_json = "\"requestBody\":{\"required\":true,\"content\":{\"application/json\":{\"schema\":" +
			                    TableFieldsToOas(table.body, true) + "}}},";
		}
		if (request_body_json.empty() && body_capable && !body_fields.empty()) {
			// No declared body: describe the fields the handler reads. A form sends the same ones.
			string properties, required;
			bool uploads = false;
			for (auto &field : body_fields) {
				auto spec = FindSpec(field);
				uploads = uploads || (spec && QuackapiIsUpload(*spec));
				auto type = expected_types.find(field);
				auto field_schema =
				    ParamSchema(type == expected_types.end() ? LogicalType::VARCHAR : type->second, spec, false);
				auto notes = ParamNotes(spec, string());
				if (!notes.empty() && field_schema.size() > 2) {
					field_schema.insert(field_schema.size() - 1, notes);
				}
				properties += (properties.empty() ? "" : ",") + JsonString(field) + ":" + field_schema;
				if (!spec || !spec->has_default) {
					required += (required.empty() ? "" : ",") + JsonString(field);
				}
			}
			string schema = "{\"type\":\"object\",\"properties\":{" + properties + "}" +
			                (required.empty() ? string() : ",\"required\":[" + required + "]") + "}";
			request_body_json = "\"requestBody\":{\"required\":" + string(required.empty() ? "false" : "true") +
			                    ",\"content\":{" +
			                    (uploads ? "\"multipart/form-data\":{\"schema\":" + schema
			                             : "\"application/json\":{\"schema\":" + schema +
			                                   "},\"application/x-www-form-urlencoded\":{\"schema\":" + schema) +
			                    "}}},";
		} else if (request_body_json.empty() && body_capable && ListContains(named_params, "body")) {
			request_body_json =
			    "\"requestBody\":{\"required\":true,\"content\":{\"application/json\":{\"schema\":{}}}},";
		}

		// response schema (exclude the columns that shape the answer)
		string response_schema;
		string content_type;
		string response_desc;
		auto response_format = StringUtil::Lower(route.response_format);
		if (route.table_api) {
			content_type = "application/json";
			const bool object_envelope = route.response_envelope == "object";
			response_desc = object_envelope ? "The row" : "The rows";
			response_schema = TableFieldsToOas(table.columns, false);
			if (!object_envelope) {
				response_schema = "{\"type\":\"array\",\"items\":" + response_schema + "}";
			}
		} else if (response_format == "sse") {
			content_type = "text/event-stream";
			response_desc = "Server-sent events, one for each row";
			response_schema = "{\"type\":\"string\"}";
		} else if (response_format == "binary") {
			content_type = "application/octet-stream";
			response_desc = "Raw binary body; the handler may provide a different content_type";
			response_schema = "{\"type\":\"string\",\"format\":\"binary\"}";
		} else if (mode == ResponseMode::HTML && response_format != "parquet") {
			content_type = "text/html";
			response_desc = "HTML response";
			response_schema = "{\"type\":\"string\",\"description\":\"Raw HTML body (single-column handler AS html)\"}";
		} else if (mode == ResponseMode::TEXT && response_format != "parquet") {
			content_type = "text/plain";
			response_desc = "Plain text response";
			response_schema = "{\"type\":\"string\",\"description\":\"Raw text body (single-column handler AS text)\"}";
		} else if (response_format == "arrow" || response_format == "arrows" || response_format == "parquet") {
			content_type =
			    response_format == "parquet" ? "application/vnd.apache.parquet" : "application/vnd.apache.arrow.stream";
			response_desc = "Binary tabular response";
			response_schema = "{\"type\":\"string\",\"format\":\"binary\"}";
		} else if (response_format == "csv" || response_format == "ndjson") {
			content_type = response_format == "csv" ? "text/csv" : "application/x-ndjson";
			response_desc = "Tabular text response";
			response_schema = "{\"type\":\"string\"}";
		} else if (data_col_names.empty() && !col_names.empty()) {
			response_desc = "Empty body (redirect / Set-Cookie control columns only)";
		} else {
			content_type = "application/json";
			const bool object_envelope =
			    StringUtil::Lower(route.response_envelope.empty() ? "array" : route.response_envelope) == "object";
			response_desc = object_envelope ? "Successful response (JSON object — single row)"
			                                : "Successful response (JSON array of row objects)";
			string props = "{";
			bool first_p = true;
			for (idx_t i = 0; i < col_names.size(); i++) {
				if (QuackapiControlColumns::IsControl(col_names[i])) {
					continue;
				}
				if (!first_p) {
					props += ",";
				}
				first_p = false;
				LogicalType t = i < col_types.size() ? col_types[i] : LogicalType::VARCHAR;
				// DuckDB does not say which columns can be NULL, so any can, unless the author promised that it is not.
				const bool not_null = !route.returns.empty() && route.returns[i].not_null;
				props += JsonString(col_names[i]) + ":" + (not_null ? DuckTypeToOas(t) : OrNull(DuckTypeToOas(t)));
			}
			props += "}";
			// Every row has every column; one without a value is null.
			string required;
			for (auto &name : data_col_names) {
				required += (required.empty() ? "" : ",") + JsonString(name);
			}
			// The columns can be unknown: a handler that is the request's SQL, or that cannot be planned right now.
			auto row_schema = data_col_names.empty() ? string("{\"type\":\"object\"}")
			                                         : "{\"type\":\"object\",\"properties\":" + props +
			                                               ",\"required\":[" + required + "]}";
			// Without EMPTY STATUS, an answer without a row is null.
			response_schema = object_envelope ? (route.empty_status == 0 ? OrNull(row_schema) : row_schema)
			                                  : "{\"type\":\"array\",\"items\":" + row_schema + "}";
		}

		OasResponses responses;
		if (!route.async_queue.empty()) {
			responses.Add("202", "Accepted as a background job. The answer will be at /jobs/{job_id}/result",
			              "application/json", JOB_ACCEPTED_SCHEMA);
		} else if (route.table_api && route.status == 204) {
			responses.Add("204", "Deleted");
		} else if (route.status == 204 || route.status == 304) {
			responses.Add(std::to_string(route.status), "Successful response, without a body");
		} else {
			responses.Add(std::to_string(route.status), response_desc, content_type, response_schema);
		}
		if (info.problem_errors) {
			responses.Add("422", "Validation error", "application/problem+json", PROBLEM_REFERENCE);
			responses.Add("default", "Any other error", "application/problem+json", PROBLEM_REFERENCE);
		} else {
			responses.Add("422", "Validation error (FastAPI-shaped detail)", "application/json", VALIDATION_SCHEMA);
		}
		if (route.empty_status != 0) {
			const auto empty_key = std::to_string(route.empty_status);
			const string empty_desc = "Empty result set (EMPTY STATUS)";
			if (route.empty_status == 204 || route.empty_status == 304) {
				responses.Add(empty_key, empty_desc);
			} else if (!route.empty_body.empty()) {
				// A BODY of its own may have any shape.
				responses.Add(empty_key, empty_desc, "application/json", "{}");
			} else if (info.problem_errors && route.empty_status >= 400) {
				responses.Add(empty_key, empty_desc, "application/problem+json", PROBLEM_REFERENCE);
			} else {
				responses.Add(empty_key, empty_desc, "application/json", DETAIL_SCHEMA);
			}
		}
		if (route.table_api && QuackapiTableRouteWrites(*route.table_api)) {
			responses.Add("403", "A row access or masking policy denies the write", "application/json", DETAIL_SCHEMA);
			responses.Add("409",
			              "Another row has the same unique value, another table refers to the row, or other requests "
			              "kept writing it",
			              "application/json", DETAIL_SCHEMA);
		}
		if (!route.idempotency_header.empty()) {
			responses.Add("409",
			              "The first request with this " + route.idempotency_header +
			                  " is still running, or its outcome is not known",
			              "application/json", DETAIL_SCHEMA);
			const string parameter =
			    "{\"name\":" + JsonString(route.idempotency_header) +
			    ",\"in\":\"header\",\"required\":" + (route.idempotency_required ? "true" : "false") +
			    ",\"description\":\"A request repeated with the same value gets the first answer again\","
			    "\"schema\":{\"type\":\"string\",\"maxLength\":255}}";
			params_json.insert(params_json.size() - 1, (params_json == "[]" ? "" : ",") + parameter);
		}

		string security = "[]";
		if (!route.require_auth.empty()) {
			string scopes;
			for (auto &scope : StringUtil::Split(route.require_scope, ' ')) {
				scopes += (scopes.empty() ? "" : ",") + JsonString(scope);
			}
			// An empty alternative is OpenAPI's way to say optional.
			security =
			    "[{" + JsonString(route.require_auth) + ":[" + scopes + "]}" + (route.auth_optional ? ",{}]" : "]");
		}

		string method_lc = StringUtil::Lower(route.method);
		string op = "{";
		op += "\"operationId\":" + JsonString(route.name) + ",";
		op += "\"summary\":" + JsonString(route.docs.summary.empty() ? route.name : route.docs.summary) + ",";
		if (!route.docs.description.empty()) {
			op += "\"description\":" + JsonString(route.docs.description) + ",";
		}
		if (route.docs.deprecated) {
			op += "\"deprecated\":true,";
		}
		// OpenAPI tags from group inheritance (CSV → JSON array)
		if (!route.docs.tags.empty()) {
			string tags_json = "[";
			bool first_tag = true;
			idx_t ti = 0;
			while (ti < route.docs.tags.size()) {
				while (ti < route.docs.tags.size() &&
				       (StringUtil::CharacterIsSpace(route.docs.tags[ti]) || route.docs.tags[ti] == ',')) {
					ti++;
				}
				if (ti >= route.docs.tags.size()) {
					break;
				}
				idx_t te = ti;
				while (te < route.docs.tags.size() && route.docs.tags[te] != ',') {
					te++;
				}
				string tag = route.docs.tags.substr(ti, te - ti);
				// trim trailing space
				while (!tag.empty() && StringUtil::CharacterIsSpace(tag.back())) {
					tag.pop_back();
				}
				if (!tag.empty()) {
					if (!first_tag) {
						tags_json += ",";
					}
					first_tag = false;
					tags_json += JsonString(tag);
				}
				ti = te;
			}
			tags_json += "]";
			if (!first_tag) {
				op += "\"tags\":" + tags_json + ",";
			}
		}
		op += request_body_json;
		op += "\"parameters\":" + params_json + ",";
		op += "\"responses\":" + responses.Json() + ",";
		op += "\"security\":" + security;
		op += "}";

		ops.push_back({oas_path, method_lc, QuackapiMergeJson(op, route.docs.openapi)});
	}

	// Group into path items
	// Collect unique paths in first-seen order
	vector<string> path_order;
	for (auto &op : ops) {
		if (!ListContains(path_order, op.oas_path)) {
			path_order.push_back(op.oas_path);
		}
	}

	string paths = "{";
	for (idx_t pi = 0; pi < path_order.size(); pi++) {
		if (pi > 0) {
			paths += ",";
		}
		auto &p = path_order[pi];
		paths += JsonString(p) + ":{";
		bool first_m = true;
		for (auto &op : ops) {
			if (op.oas_path != p) {
				continue;
			}
			if (!first_m) {
				paths += ",";
			}
			first_m = false;
			paths += JsonString(op.method_lc) + ":" + op.operation_json;
		}
		paths += "}";
	}
	string job_security;
	for (auto &route : routes) {
		if (route.async_queue.empty()) {
			continue;
		}
		const auto entry = route.require_auth.empty() ? "{}" : "{" + JsonString(route.require_auth) + ":[]}";
		if (!StringUtil::Contains(job_security, entry)) {
			job_security += (job_security.empty() ? "" : ",") + entry;
		}
	}
	if (!job_security.empty()) {
		AppendJobPaths(paths, "[" + job_security + "]");
	}
	paths += "}";

	// securitySchemes
	string schemes = "{";
	for (idx_t i = 0; i < auths.size(); i++) {
		if (i > 0) {
			schemes += ",";
		}
		auto &a = auths[i];
		schemes += JsonString(a.name) + ":";
		if (a.kind == QuackapiAuthKind::BASIC) {
			schemes += "{\"type\":\"http\",\"scheme\":\"basic\"}";
		} else if (!a.token_url.empty()) {
			schemes += "{\"type\":\"oauth2\",\"flows\":{\"password\":{\"tokenUrl\":" + JsonString(a.token_url) +
			           ",\"scopes\":{}}}}";
		} else if (QuackapiAuthIsJwt(a.kind)) {
			schemes += "{\"type\":\"http\",\"scheme\":\"bearer\",\"bearerFormat\":\"JWT\"}";
		} else {
			const auto &name = !a.header.empty() ? a.header : !a.query_param.empty() ? a.query_param : a.cookie;
			const auto place = !a.header.empty() ? "header" : !a.query_param.empty() ? "query" : "cookie";
			schemes += string("{\"type\":\"apiKey\",\"in\":\"") + place + "\",\"name\":" + JsonString(name) +
			           (a.kind == QuackapiAuthKind::HMAC
			                ? ",\"description\":\"A signature of the request body, made by the sender\"}"
			                : "}");
		}
	}
	schemes += "}";

	string doc = "{";
	doc += "\"openapi\":\"3.1.0\",";
	doc += "\"info\":{";
	doc += "\"title\":" + JsonString(info.title.empty() ? "quackapi" : info.title) + ",";
	doc += "\"version\":" + JsonString(info.version.empty() ? "0.2.0" : info.version) + ",";
	doc += "\"description\":" +
	       JsonString(!info.description.empty()
	                      ? info.description
	                      : "Generated from the live quackapi_routes() + quackapi_auths() registries. "
	                        "Response schemas come from Prepare() column metadata. Path params :id → {id}. "
	                        "require_auth maps to security schemes.") +
	       "},";
	// The host the document came from, so that "Try it out" also works behind a proxy or a public name.
	doc += "\"servers\":[{\"url\":\"/\"}],";
	doc += "\"paths\":" + paths + ",";
	doc += "\"components\":{\"securitySchemes\":" + schemes;
	if (info.problem_errors) {
		doc += string(",\"schemas\":{\"Problem\":") + PROBLEM_SCHEMA + "}";
	}
	doc += "}";
	doc += "}";
	return QuackapiMergeJson(doc, info.openapi);
}

//! Text for an HTML page.
static string HtmlEscape(const string &text) {
	auto result = StringUtil::Replace(text, "&", "&amp;");
	result = StringUtil::Replace(result, "<", "&lt;");
	result = StringUtil::Replace(result, ">", "&gt;");
	return StringUtil::Replace(result, "\"", "&quot;");
}

//! JSON for a <script>: nothing in it can close the element.
static string ScriptJson(const string &json) {
	return StringUtil::Replace(json, "<", "\\u003c");
}

//! The page's own path, without its last part, plus the description's: right wherever a proxy has put the server.
static string DescriptionUrlScript(const string &page_path, const QuackapiApiInfo &info) {
	return "window.location.pathname.replace(/\\/$/, \"\").slice(0, -" + std::to_string(page_path.size()) + ") + " +
	       ScriptJson(JsonString(info.openapi_url));
}

static string FillPage(string page, const string &page_path, const QuackapiApiInfo &info, const string &assets) {
	auto parameters = info.swagger_ui_parameters.empty() ? string("{}") : info.swagger_ui_parameters;
	page = StringUtil::Replace(page, "%TITLE%", HtmlEscape(info.title.empty() ? "quackapi" : info.title));
	page = StringUtil::Replace(page, "%ASSETS%", HtmlEscape(assets));
	page = StringUtil::Replace(page, "%OPENAPI%", DescriptionUrlScript(page_path, info));
	return StringUtil::Replace(page, "%PARAMETERS%", ScriptJson(parameters));
}

string OpenApiDocsHtml(const QuackapiApiInfo &info) {
	// Swagger UI 5.x from unpkg CDN, pointing at /openapi.json (same origin).
	return FillPage(R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>%TITLE% — interactive API docs</title>
  <link rel="stylesheet" href="%ASSETS%/swagger-ui.css" />
  <style>
    html { box-sizing: border-box; overflow-y: scroll; }
    *, *::before, *::after { box-sizing: inherit; }
    body { margin: 0; background: #fafafa; font-family: system-ui, sans-serif; }
    .banner {
      background: #1b1b1b; color: #f0f0f0; padding: 0.75rem 1.25rem;
      font-size: 0.9rem; border-bottom: 3px solid #00c853;
    }
    .banner code { background: #333; padding: 0.1rem 0.35rem; border-radius: 3px; }
    .banner a { color: #69f0ae; }
  </style>
</head>
<body>
  <div class="banner">
    <strong>quackapi</strong> — live OpenAPI from <code>/openapi.json</code>
    (route registry + Prepare() types). Built-in; not listed in <code>quackapi_routes()</code>.
  </div>
  <div id="swagger-ui"></div>
  <script src="%ASSETS%/swagger-ui-bundle.js" crossorigin></script>
  <script src="%ASSETS%/swagger-ui-standalone-preset.js" crossorigin></script>
  <script>
    window.onload = function () {
      window.ui = SwaggerUIBundle(Object.assign({
        // Next to this page, wherever a proxy has put it.
        url: %OPENAPI%,
        dom_id: "#swagger-ui",
        deepLinking: true,
        presets: [SwaggerUIBundle.presets.apis, SwaggerUIStandalonePreset],
        plugins: [SwaggerUIBundle.plugins.DownloadUrl],
        layout: "StandaloneLayout",
        tryItOutEnabled: true,
        supportedSubmitMethods: ["get", "post", "put", "delete", "patch", "head"]
      }, %PARAMETERS%));
    };
  </script>
</body>
</html>
)HTML",
	                info.docs_url, info,
	                info.docs_assets.empty() ? "https://unpkg.com/swagger-ui-dist@5.17.14" : info.docs_assets);
}

string OpenApiRedocHtml(const QuackapiApiInfo &info) {
	return FillPage(R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8" />
  <title>%TITLE% — ReDoc</title>
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <style>body { margin: 0; padding: 0; }</style>
</head>
<body>
  <div id="redoc"></div>
  <script src="%ASSETS%/redoc.standalone.js"></script>
  <script>Redoc.init(%OPENAPI%, {}, document.getElementById("redoc"));</script>
</body>
</html>
)HTML",
	                info.redoc_url, info,
	                info.docs_assets.empty() ? "https://cdn.redoc.ly/redoc/latest/bundles" : info.docs_assets);
}

} // namespace duckdb
