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
#include "quackapi_jobs.hpp"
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

//! Extract path parameter names from :name / {name} segments.
vector<string> PathParamNames(const string &pattern) {
	vector<string> names;
	for (auto &ps : QuackapiSplitPath(pattern)) {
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
	auto segments = QuackapiSplitPath(pattern);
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

//! DuckDB LogicalType → OpenAPI 3.1 schema fragment (JSON object body).
string DuckTypeToOas(const LogicalType &type) {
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
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
		return "{\"type\":\"integer\",\"format\":\"int64\"}";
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
		return "{\"type\":\"array\",\"items\":" + DuckTypeToOas(ListType::GetChildType(type)) + "}";
	case LogicalTypeId::ARRAY:
		return "{\"type\":\"array\",\"items\":" + DuckTypeToOas(ArrayType::GetChildType(type)) + "}";
	case LogicalTypeId::STRUCT: {
		auto &children = StructType::GetChildTypes(type);
		string properties = "{";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				properties += ",";
			}
			properties += JsonString(children[i].first.GetIdentifierName()) + ":" + DuckTypeToOas(children[i].second);
		}
		return "{\"type\":\"object\",\"properties\":" + properties + "}}";
	}
	case LogicalTypeId::TUPLE: {
		vector<string> items;
		for (auto &child : StructType::GetChildTypes(type)) {
			items.push_back(DuckTypeToOas(child.second));
		}
		return "{\"type\":\"array\",\"prefixItems\":[" + StringUtil::Join(items, ",") + "]}";
	}
	case LogicalTypeId::MAP:
		return "{\"type\":\"object\",\"additionalProperties\":" + DuckTypeToOas(MapType::ValueType(type)) + "}";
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

void AppendOasProperty(string &schema, const string &name, const string &json_value) {
	if (schema.size() > 1) {
		schema += ",";
	}
	schema += JsonString(name) + ":" + json_value;
}

//! {"type":"object","properties":{...},"required":[...]} from finished members and names. `more` goes last.
string ObjectToOas(const vector<string> &properties, const vector<string> &required, const string &more = string()) {
	return "{\"type\":\"object\",\"properties\":{" + StringUtil::Join(properties, ",") + "}" +
	       (required.empty() ? "" : ",\"required\":[" + StringUtil::Join(required, ",") + "]") + more + "}";
}

//! The schema for the columns or body fields of a table route.
string TableFieldsToOas(const vector<QuackapiTableField> &fields, bool is_body) {
	vector<string> properties, required;
	for (auto &field : fields) {
		auto schema = DuckTypeToOas(field.type);
		if (field.nullable && schema != "{}") {
			// OpenAPI 3.1 uses JSON Schema null, not the 3.0 nullable keyword.
			schema = "{\"anyOf\":[" + schema + ",{\"type\":\"null\"}]}";
		}
		if (!field.description.empty()) {
			schema.pop_back();
			AppendOasProperty(schema, "description", JsonString(field.description));
			schema += "}";
		}
		properties.push_back(JsonString(field.name) + ":" + schema);
		if (field.required) {
			required.push_back(JsonString(field.name));
		}
	}
	return ObjectToOas(properties, required, is_body ? ",\"additionalProperties\":false" : "");
}

//! "<status>":{...} for an error with a {"detail": "..."} body.
string ErrorResponseOas(const char *status, const string &description) {
	return string("\"") + status + "\":{\"description\":" + JsonString(description) +
	       ",\"content\":{\"application/json\":{\"schema\":{\"type\":\"object\",\"properties\":{\"detail\":{\"type\":"
	       "\"string\"}}}}}}";
}

//! "requestBody":{...}, for the member list of an operation. `media_types` is the finished "content".
string RequestBodyOas(bool required, const string &media_types, const string &description = string()) {
	return "\"requestBody\":{\"required\":" + string(required ? "true" : "false") +
	       (description.empty() ? string() : ",\"description\":" + JsonString(description)) + ",\"content\":{" +
	       media_types + "}},";
}

string MediaTypeOas(const string &content_type, const string &schema) {
	return JsonString(content_type) + ":{\"schema\":" + schema + "}";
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

//! The name a client sends for a parameter that is not a query parameter of the same name.
string WireName(const QuackapiParamSpec &spec) {
	if (!spec.external_name.empty()) {
		return spec.external_name;
	}
	return spec.source == QuackapiParamSource::HEADER ? StringUtil::Replace(spec.name, "_", "-") : spec.name;
}

void AppendItemLimits(string &schema, const QuackapiParamSpec &spec) {
	if (spec.has_min_items) {
		AppendOasProperty(schema, "minItems", std::to_string(spec.min_items));
	}
	if (spec.has_max_items) {
		AppendOasProperty(schema, "maxItems", std::to_string(spec.max_items));
	}
}

void AppendValueLimits(string &schema, const QuackapiParamSpec &spec) {
	if (spec.has_ge) {
		AppendOasProperty(schema, "minimum", spec.ge.ToString());
	}
	if (spec.has_gt) {
		AppendOasProperty(schema, "exclusiveMinimum", spec.gt.ToString());
	}
	if (spec.has_le) {
		AppendOasProperty(schema, "maximum", spec.le.ToString());
	}
	if (spec.has_lt) {
		AppendOasProperty(schema, "exclusiveMaximum", spec.lt.ToString());
	}
	if (spec.has_min_length) {
		AppendOasProperty(schema, "minLength", std::to_string(spec.min_length));
	}
	if (spec.has_max_length) {
		AppendOasProperty(schema, "maxLength", std::to_string(spec.max_length));
	}
	if (spec.has_multiple_of) {
		AppendOasProperty(schema, "multipleOf", spec.multiple_of.ToString());
	}
	if (!spec.pattern.empty()) {
		AppendOasProperty(schema, "pattern", JsonString(spec.pattern));
	}
}

//! The DEFAULT of a parameter as JSON. Empty when it has no JSON form.
string DefaultJson(const QuackapiParamSpec &spec, const LogicalType &type) {
	if (type.id() == LogicalTypeId::VARIANT) {
		return VariantDefaultJson(spec);
	}
	if (spec.default_is_null) {
		return "null";
	}
	if (type.id() == LogicalTypeId::VARCHAR) {
		return JsonString(spec.default_raw);
	}
	auto cast = Value(spec.default_raw).DefaultTryCastAs(type);
	// Quoted unless the type is a JSON number, boolean or container. NaN and the infinities have no JSON form and
	// come back as null, which is not this parameter's default.
	auto value = cast ? QuackapiValueToJson(*cast) : string();
	return value == "null" ? string() : value;
}

//! No value satisfies the constraints of a VARIANT parameter, such as numeric bounds on text.
constexpr const char *NOTHING_SCHEMA = "{\"not\":{}}";

//! What a VARIANT parameter takes: its constraints say whether that is a number or text.
string VariantToOas(const QuackapiParamSpec *spec, bool text_wire) {
	const bool lengths = spec && (spec->has_min_length || spec->has_max_length);
	if (spec && HasNumericParamBounds(*spec)) {
		return text_wire || lengths ? NOTHING_SCHEMA : "{\"type\":\"number\"}";
	}
	return text_wire || lengths ? "{\"type\":\"string\"}" : DuckTypeToOas(LogicalType::VARIANT());
}

//! The schema of a parameter. `text_wire`: it arrives as text (path, query, header, cookie), not as a JSON value.
string ParamSchema(LogicalType type, const QuackapiParamSpec *spec, bool text_wire) {
	type = QuackapiParamType(spec, type);
	const bool list = type.id() == LogicalTypeId::LIST;
	if (spec && QuackapiIsUpload(*spec)) {
		const string file = "{\"type\":\"string\",\"format\":\"binary\"}";
		if (!list) {
			return file;
		}
		auto schema = "{\"type\":\"array\",\"items\":" + file;
		AppendItemLimits(schema, *spec);
		return schema + "}";
	}
	if (spec && list) {
		// The constraints apply to each value of the list.
		QuackapiParamSpec element = *spec;
		element.has_default = false;
		element.type_name.clear();
		auto schema = "{\"type\":\"array\",\"items\":" + ParamSchema(ListType::GetChildType(type), &element, text_wire);
		auto value = Value(spec->default_raw).DefaultTryCastAs(type);
		if (spec->has_default && !spec->default_is_null && value) {
			AppendOasProperty(schema, "default", QuackapiValueToJson(*value));
		}
		AppendItemLimits(schema, *spec);
		return schema + "}";
	}
	const bool variant = type.id() == LogicalTypeId::VARIANT;
	auto schema = variant ? VariantToOas(spec, text_wire) : ParamTypeToOas(type);
	if (!spec) {
		return schema;
	}
	const bool possible = schema != NOTHING_SCHEMA;
	schema.pop_back();
	if (possible) {
		AppendValueLimits(schema, *spec);
	}
	if (spec->has_default) {
		if (spec->default_is_null && !text_wire && variant) {
			// OpenAPI 3.1 uses JSON Schema null, not the 3.0 nullable keyword.
			schema = "{\"anyOf\":[" + schema + "},{\"type\":\"null\"}]";
		} else if (spec->default_is_null) {
			AppendOasProperty(schema, "nullable", "true");
		}
		auto value = DefaultJson(*spec, type);
		if (!value.empty()) {
			AppendOasProperty(schema, "default", value);
		}
	}
	return schema + "}";
}

} // namespace

static constexpr const char *VALIDATION_RESPONSE =
    "\"422\":{\"description\":\"Validation error (FastAPI-shaped "
    "detail)\",\"content\":{\"application/json\":{\"schema\":"
    "{\"type\":\"object\",\"properties\":{\"detail\":{\"type\":\"array\",\"items\":{\"type\":\"object\"}}}}}}}";
static constexpr const char *PROBLEM_RESPONSES =
    "\"422\":{\"description\":\"Validation error\",\"content\":{\"application/problem+json\":{\"schema\":"
    "{\"$ref\":\"#/components/schemas/Problem\"}}}},"
    "\"default\":{\"description\":\"Any other error\",\"content\":{\"application/problem+json\":{\"schema\":"
    "{\"$ref\":\"#/components/schemas/Problem\"}}}}";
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
static string JobPaths(const string &security) {
	static const char *const PARAMETER =
	    R"("parameters":[{"name":"job_id","in":"path","required":true,"schema":{"type":"string"}}])";
	const auto not_found = "," + ErrorResponseOas("404", "No such job, or another caller's");
	return string(R"("/jobs/{job_id}":{"get":{"operationId":"job_status","summary":"How a background job is doing",)") +
	       PARAMETER +
	       R"(,"responses":{"200":{"description":"The job","content":{"application/json":{"schema":)"
	       R"({"type":"object","properties":{"job_id":{"type":"string"},"route":{"type":"string"},)"
	       R"("status":{"type":"string","enum":["queued","running","done","failed"]},"attempts":{"type":"integer"},)"
	       R"("created_at":{"type":"string","format":"date-time"},"finished_at":{"type":["string","null"],"format":"date-time"},"status_url":{"type":"string"},)"
	       R"("progress":{"type":"number"},"message":{"type":"string"},"error":{"type":"object"},"response_status":{"type":"integer"},"result_url":{"type":"string"},)"
	       R"("result":{}}}}}})" +
	       not_found + "},\"security\":" + security + "}," +
	       R"("delete":{"operationId":"cancel_job","summary":"Cancels a background job that has not ended",)" +
	       PARAMETER + R"(,"responses":{"200":{"description":"The job, which is now failed"},)" +
	       ErrorResponseOas("409", "The job had ended") + not_found + "},\"security\":" + security + "}}" +
	       string(
	           R"(,"/jobs/{job_id}/result":{"get":{"operationId":"job_result","summary":"The answer of a background job",)") +
	       PARAMETER + R"(,"responses":{"200":{"description":"The route's own answer, with its own status"},)" +
	       R"("202":{"description":"Not finished; try again after Retry-After seconds","content":{"application/json":{"schema":)" +
	       JOB_ACCEPTED_SCHEMA + "}}}" + not_found + "},\"security\":" + security + "}}";
}

namespace {

//! The columns of an answer, without the ones that shape it (status, headers, ...).
struct AnswerColumns {
	vector<string> names;
	vector<LogicalType> types;

	void Add(const string &name, const LogicalType &type) {
		if (!QuackapiControlColumns::IsControl(name)) {
			names.push_back(name);
			types.push_back(type);
		}
	}
};

//! Writes the OpenAPI operation of one route.
class OpenApiOperation {
public:
	OpenApiOperation(Connection &con, const QuackapiRoute &route, bool problem_errors)
	    : route(route), problem_errors(problem_errors), path_params(PathParamNames(route.pattern)),
	      body_capable(QuackapiMethodHasBody(route.method)) {
		Describe(con);
		described_body = !route.body_schema.empty() || !route.body_type.empty() ||
		                 std::any_of(route.params.begin(), route.params.end(),
		                             [&](const QuackapiParamSpec &spec) { return IsVariantBodyField(&spec); });
	}

	string Write() const {
		const auto &docs = route.docs;
		string result = "{\"operationId\":" + JsonString(route.name) +
		                ",\"summary\":" + JsonString(docs.summary.empty() ? route.name : docs.summary) + ",";
		if (!docs.description.empty()) {
			result += "\"description\":" + JsonString(docs.description) + ",";
		}
		if (docs.deprecated) {
			result += "\"deprecated\":true,";
		}
		vector<string> tags;
		for (auto &tag : StringUtil::Split(docs.tags, ',')) {
			StringUtil::Trim(tag);
			if (!tag.empty()) {
				tags.push_back(JsonString(tag));
			}
		}
		if (!tags.empty()) {
			result += "\"tags\":[" + StringUtil::Join(tags, ",") + "],";
		}
		result += RequestBody() + "\"parameters\":[" + StringUtil::Join(Parameters(), ",") + "],\"responses\":{" +
		          StringUtil::Join(Responses(), ",") + "},\"security\":" + Security() + "}";
		return QuackapiMergeJson(result, docs.openapi);
	}

private:
	//! Find out what the handler takes and answers with, by planning it.
	void Describe(Connection &con) {
		vector<string> names;
		vector<LogicalType> types;
		// An exec route (`AS $sql`) documents its one parameter; its response
		// columns depend on the request, so it advertises none.
		string exec_param;
		const bool exec_route = QuackapiExecRouteParam(route.handler_sql, exec_param);
		if (route.table_api) {
			try {
				table = QuackapiDescribeTableRoute(con, *route.table_api);
			} catch (std::exception &) {
				// The table was dropped. Its routes answer with an error; the rest of the document stands.
			}
		}
		if (route.body_arrow) {
			QuackapiSetRequestBody(con, route, nullptr);
		}
		if (QuackapiScript::Is(route.handler_sql)) {
			try {
				auto description = QuackapiDescribeScript(con, QuackapiScript::Parse(route.handler_sql),
				                                          QuackapiDeclaredParams(con, route));
				names = std::move(description.names);
				types = std::move(description.types);
				expected_types = std::move(description.expected_types);
				for (auto &entry : description.named_parameters) {
					named_params.push_back(entry.first.GetIdentifierName());
				}
			} catch (std::exception &) {
				// Like a statement that no longer plans: the route stays in the document without its columns.
			}
		} else {
			auto prepared = con.Prepare(exec_route ? "SELECT $" + exec_param + "::VARCHAR" : route.handler_sql);
			if (!prepared->HasError()) {
				if (!exec_route) {
					auto columns = QuackapiDescribeAnswer(con, route, *prepared);
					names = std::move(columns.names);
					types = std::move(columns.types);
					RecoverAlias(names);
				}
				expected_types = prepared->GetExpectedParameterTypes();
				// The parameters of a generated write are its body fields.
				if (!route.table_api || route.table_api->operation == QuackapiTableOperation::LIST) {
					for (auto &entry : prepared->GetNamedParameterMap()) {
						named_params.push_back(entry.first.GetIdentifierName());
					}
				}
			}
		}
		SortParameters();
		if (!route.returns.empty()) {
			// What the author promised, also where the columns depend on the request.
			for (auto &column : route.returns) {
				columns.Add(column.name, column.type);
			}
			return;
		}
		for (idx_t i = 0; i < names.size(); i++) {
			columns.Add(names[i], types[i]);
		}
	}

	//! DuckDB can defer binding a parameterized SELECT and report a placeholder
	//! column named "unknown". Recover an explicit SELECT alias from the AST.
	void RecoverAlias(vector<string> &names) const {
		if (names.size() != 1 || names[0] != "unknown") {
			return;
		}
		try {
			auto parser = Parser::GetBuiltinParser();
			parser.ParseQuery(route.handler_sql);
			if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
				return;
			}
			auto &statement = parser.statements[0]->Cast<SelectStatement>();
			if (!statement.node || statement.node->type != QueryNodeType::SELECT_NODE) {
				return;
			}
			auto &select = statement.node->Cast<SelectNode>();
			if (select.select_list.size() == 1 && select.select_list[0]->HasAlias()) {
				names[0] = select.select_list[0]->GetAlias().GetIdentifierName();
			}
		} catch (...) {
			// Leave the planner's metadata unchanged when the SQL is not a simple SELECT.
		}
	}

	//! The order in which the route declares its parameters, then the one in which its SQL uses them.
	void SortParameters() {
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
	}

	const QuackapiParamSpec *FindSpec(const string &name) const {
		for (auto &spec : route.params) {
			if (StringUtil::CIEquals(spec.name, name)) {
				return &spec;
			}
		}
		return nullptr;
	}

	//! What the handler expects of a parameter; text when the planner does not say.
	LogicalType ExpectedType(const string &name) const {
		auto entry = expected_types.find(name);
		return entry == expected_types.end() ? LogicalType::VARCHAR : entry->second;
	}

	//! Whether the client may send this parameter in the JSON body instead of as text.
	bool IsVariantBodyField(const QuackapiParamSpec *spec) const {
		return body_capable && spec && IsVariantParam(*spec) && spec->source != QuackapiParamSource::HEADER &&
		       spec->source != QuackapiParamSource::COOKIE && !ListContains(path_params, spec->name) &&
		       spec->external_name.empty() && ListContains(named_params, spec->name);
	}

	//! Whether the handler gets this parameter from something other than what the client names.
	bool IsInternal(const string &name) const {
		if (IsClaimsParamName(name) ||
		    (!route.async_queue.empty() && !FindSpec(name) && QuackapiIsJobParameter(name)) || name == "request_id" ||
		    name == "trace_id" || name == "span_id" || (!route.page_keys.empty() && QuackapiIsPageKeyParameter(name))) {
			return true;
		}
		auto spec = FindSpec(name);
		return spec ? spec->hidden : name == "query_string" && !ListContains(path_params, name);
	}

	bool IsWholeBody(const string &name) const {
		return (body_capable || route.body_blob) && StringUtil::CIEquals(name, "body");
	}

	//! A field of the body rather than a query parameter: an undeclared name on a method with a body, unless the
	//! body is described by something that leaves it out: a declaration, or the VARIANT parameters.
	bool IsBodyField(const string &name) const {
		if (!body_capable || route.body_blob) {
			return false;
		}
		auto spec = FindSpec(name);
		if (spec && QuackapiIsUpload(*spec)) {
			return true;
		}
		if (spec && (spec->source == QuackapiParamSource::HEADER || spec->source == QuackapiParamSource::COOKIE ||
		             !spec->external_name.empty() || IsVariantBodyField(spec))) {
			return false;
		}
		auto key = JsonString(name);
		return !described_body || StringUtil::Contains(route.body_schema, key) ||
		       StringUtil::Contains(route.body_type, key);
	}

	//! The parameters of the handler that a client sends in the path's query, a header, a cookie or a body field.
	vector<string> ClientParameters(bool body_fields) const {
		vector<string> result;
		for (auto &name : named_params) {
			if (!IsWholeBody(name) && !IsInternal(name) && !ListContains(path_params, name) &&
			    IsBodyField(name) == body_fields) {
				result.push_back(name);
			}
		}
		return result;
	}

	static string Parameter(const string &name, const string &place, bool required, const string &notes,
	                        const string &schema) {
		return "{\"name\":" + JsonString(name) + ",\"in\":" + JsonString(place) +
		       ",\"required\":" + (required ? "true" : "false") + notes + ",\"schema\":" + schema + "}";
	}

	vector<string> Parameters() const {
		vector<string> result;
		for (auto &name : path_params) {
			auto spec = FindSpec(name);
			result.push_back(
			    Parameter(name, "path", true, ParamNotes(spec, string()), ParamSchema(ExpectedType(name), spec, true)));
		}
		for (auto &name : ClientParameters(false)) {
			auto spec = FindSpec(name);
			string place = "query";
			auto wire_name = name;
			if (spec && spec->source == QuackapiParamSource::HEADER) {
				place = "header";
				wire_name = WireName(*spec);
			} else if (spec && spec->source == QuackapiParamSource::COOKIE) {
				place = "cookie";
				wire_name = WireName(*spec);
			} else if (spec && !spec->external_name.empty()) {
				wire_name = spec->external_name;
			}
			const bool required = !(spec && spec->has_default) && !IsVariantBodyField(spec);
			result.push_back(Parameter(wire_name, place, required, ParamNotes(spec, ParameterDescription(name, spec)),
			                           ParamSchema(ExpectedType(name), spec, true)));
		}
		for (auto &field : table.query) {
			result.push_back(Parameter(field.name, "query", false, ",\"description\":" + JsonString(field.description),
			                           DuckTypeToOas(field.type)));
		}
		if (!route.idempotency_header.empty()) {
			result.push_back(
			    Parameter(route.idempotency_header, "header", route.idempotency_required,
			              ",\"description\":\"A request repeated with the same value gets the first answer again\"",
			              "{\"type\":\"string\",\"maxLength\":255}"));
		}
		return result;
	}

	//! What there is to say about a parameter beyond its own DESCRIPTION.
	string ParameterDescription(const string &name, const QuackapiParamSpec *spec) const {
		if (IsVariantBodyField(spec)) {
			if (HasNumericParamBounds(*spec)) {
				return "Text input cannot satisfy numeric VARIANT bounds; supply a JSON number in the request body.";
			}
			if (spec->has_default) {
				return "May be supplied as a text parameter or JSON body value; the parameter value takes precedence.";
			}
			return "Supply this value as a parameter or in the JSON body; at least one is "
			       "required, and the parameter takes precedence.";
		}
		if (!route.page_keys.empty() && name == "limit") {
			return "Rows per page";
		}
		if (!route.page_keys.empty() && name == "after") {
			return "Where the page starts: the value in the Link header of the page before it";
		}
		return string();
	}

	//! The "requestBody" member with a comma after it, or nothing.
	string RequestBody() const {
		static const string BINARY = "{\"type\":\"string\",\"format\":\"binary\"}";
		if (!table.body.empty()) {
			return RequestBodyOas(true, MediaTypeOas("application/json", TableFieldsToOas(table.body, true)));
		}
		if (route.body_arrow) {
			return RequestBodyOas(
			    true, MediaTypeOas(QUACKAPI_ARROW_STREAM_TYPE, BINARY),
			    "The rows as an Arrow IPC stream or file" +
			        (route.body_columns.empty() ? string() : ", with the columns " + route.body_columns));
		}
		if (route.body_blob) {
			return RequestBodyOas(true, MediaTypeOas("application/octet-stream", BINARY));
		}
		if (described_body) {
			return DescribedBody();
		}
		if (!body_capable) {
			return string();
		}
		auto fields = ClientParameters(true);
		if (!fields.empty()) {
			return FieldsBody(fields);
		}
		return ListContains(named_params, "body") ? RequestBodyOas(true, MediaTypeOas("application/json", "{}"))
		                                          : string();
	}

	//! A body that BODY SCHEMA, BODY TYPE or VARIANT parameters describe.
	string DescribedBody() const {
		vector<string> schemas;
		if (!route.body_schema.empty()) {
			schemas.push_back(route.body_schema);
		}
		const auto declared_type = ",\"x-duckdb-json-transform\":" + JsonString(route.body_type);
		if (!route.body_type.empty()) {
			// BODY TYPE is DuckDB's native json_transform structure. Project its
			// STRUCT/LIST/scalar shape and retain the exact declaration for
			// DuckDB-aware clients.
			schemas.push_back(QuackapiDuckdbTransformToOpenApi(route.body_type));
			if (schemas.size() == 2) {
				schemas = {"{\"allOf\":[" + StringUtil::Join(schemas, ",") + "]" + declared_type + "}"};
			} else {
				schemas[0].pop_back();
				schemas[0] += declared_type + "}";
			}
		}
		const bool declared = !schemas.empty();

		vector<string> properties, required;
		bool has_required = false;
		for (auto &spec : route.params) {
			if (!IsVariantBodyField(&spec)) {
				continue;
			}
			properties.push_back(JsonString(spec.name) + ":" + ParamSchema(LogicalType::VARIANT(), &spec, false));
			if (!spec.has_default) {
				has_required = true;
				if (HasNumericParamBounds(spec)) {
					required.push_back(JsonString(spec.name));
				}
			}
		}
		string description;
		if (!properties.empty()) {
			schemas.push_back(ObjectToOas(properties, required));
			if (!required.empty()) {
				description = "A JSON body is required for numeric-constrained VARIANT parameters.";
			} else if (has_required) {
				description = "VARIANT values may also be supplied as text parameters; at least one required value "
				              "must be present. Text parameters take precedence when both locations provide a value.";
			} else {
				description = "VARIANT values may be supplied as text parameters or JSON body values; defaults apply "
				              "when omitted, and text parameters take precedence when both locations provide a value.";
			}
		}
		const auto schema = schemas.size() == 1 ? schemas[0] : "{\"allOf\":[" + StringUtil::Join(schemas, ",") + "]}";
		return RequestBodyOas(declared || !required.empty(), MediaTypeOas("application/json", schema), description);
	}

	//! A body that nothing describes, from the fields that the handler reads. A form sends the same ones.
	string FieldsBody(const vector<string> &fields) const {
		vector<string> properties, required;
		bool uploads = false;
		for (auto &field : fields) {
			auto spec = FindSpec(field);
			uploads = uploads || (spec && QuackapiIsUpload(*spec));
			auto schema = ParamSchema(ExpectedType(field), spec, false);
			auto notes = ParamNotes(spec, string());
			if (!notes.empty() && schema.size() > 2) {
				schema.insert(schema.size() - 1, notes);
			}
			properties.push_back(JsonString(field) + ":" + schema);
			if (!spec || !spec->has_default) {
				required.push_back(JsonString(field));
			}
		}
		const auto schema = ObjectToOas(properties, required);
		return RequestBodyOas(!required.empty(), uploads
		                                             ? MediaTypeOas("multipart/form-data", schema)
		                                             : MediaTypeOas("application/json", schema) + "," +
		                                                   MediaTypeOas("application/x-www-form-urlencoded", schema));
	}

	static string Response(const string &status, const string &description, const string &content_type,
	                       const string &schema) {
		return JsonString(status) + ":{\"description\":" + JsonString(description) + ",\"content\":{" +
		       MediaTypeOas(content_type, schema) + "}}";
	}

	//! The answer of a request that went well.
	string Answer() const {
		const auto status = std::to_string(route.status);
		const auto format = StringUtil::Lower(route.response_format);
		const bool one_row = StringUtil::Lower(route.response_envelope) == "object";
		auto rows = [&](const string &row) {
			return one_row ? row : "{\"type\":\"array\",\"items\":" + row + "}";
		};
		if (route.table_api) {
			return Response(status, one_row ? "The row" : "The rows", "application/json",
			                rows(TableFieldsToOas(table.columns, false)));
		}
		if (format == "sse") {
			return Response(status, "Server-sent events, one for each row", "text/event-stream",
			                "{\"type\":\"string\"}");
		}
		if (format == "binary") {
			return Response(status, "Raw binary body; the handler may provide a different content_type",
			                "application/octet-stream", "{\"type\":\"string\",\"format\":\"binary\"}");
		}
		const auto mode = ResponseModeFor(columns.names);
		if (mode == ResponseMode::HTML) {
			return Response(status, "HTML response", "text/html",
			                "{\"type\":\"string\",\"description\":\"Raw HTML body (single-column handler AS html)\"}");
		}
		if (mode == ResponseMode::TEXT) {
			return Response(status, "Plain text response", "text/plain",
			                "{\"type\":\"string\",\"description\":\"Raw text body (single-column handler AS text)\"}");
		}
		if (format == "arrow" || format == "arrows" || format == "parquet") {
			return Response(status, "Binary tabular response",
			                format == "parquet" ? "application/vnd.apache.parquet"
			                                    : "application/vnd.apache.arrow.stream",
			                "{\"type\":\"string\",\"format\":\"binary\"}");
		}
		if (format == "csv" || format == "ndjson") {
			return Response(status, "Tabular text response", format == "csv" ? "text/csv" : "application/x-ndjson",
			                "{\"type\":\"string\"}");
		}
		if (columns.names.empty()) {
			return Response(status, "Empty body (redirect / Set-Cookie control columns only)", "application/json",
			                "{\"type\":\"string\",\"maxLength\":0}");
		}
		vector<string> properties, required;
		for (idx_t i = 0; i < columns.names.size(); i++) {
			// Every row has every column; one without a value is null.
			required.push_back(JsonString(columns.names[i]));
			properties.push_back(required.back() + ":" + DuckTypeToOas(columns.types[i]));
		}
		return Response(status,
		                one_row ? "Successful response (JSON object — single row)"
		                        : "Successful response (JSON array of row objects)",
		                "application/json", rows(ObjectToOas(properties, required)));
	}

	vector<string> Responses() const {
		vector<string> result;
		if (!route.async_queue.empty()) {
			result.push_back(Response("202",
			                          "Accepted as a background job. The answer will be at /jobs/{job_id}/result",
			                          "application/json", JOB_ACCEPTED_SCHEMA));
		} else if (route.table_api && route.status == 204) {
			result.push_back("\"204\":{\"description\":\"Deleted\"}");
		} else {
			result.push_back(Answer());
		}
		result.push_back(problem_errors ? PROBLEM_RESPONSES : VALIDATION_RESPONSE);
		if (route.empty_status != 0) {
			// A BODY of its own may have any shape.
			const bool problem = problem_errors && route.empty_status >= 400 && route.empty_body.empty();
			result.push_back(Response(std::to_string(route.empty_status), "Empty result set (EMPTY STATUS)",
			                          problem ? "application/problem+json" : "application/json",
			                          problem
			                              ? "{\"$ref\":\"#/components/schemas/Problem\"}"
			                              : "{\"type\":\"object\",\"properties\":{\"detail\":{\"type\":\"string\"}}}"));
		}
		if (route.table_api && QuackapiTableRouteWrites(*route.table_api)) {
			result.push_back(ErrorResponseOas("403", "A row access or masking policy denies the write"));
			result.push_back(ErrorResponseOas("409", "Another row has the same unique value, another table refers to "
			                                         "the row, or other requests kept writing it"));
		}
		if (!route.idempotency_header.empty()) {
			result.push_back(ErrorResponseOas("409", "The first request with this " + route.idempotency_header +
			                                             " is still running, or its outcome is not known"));
		}
		return result;
	}

	string Security() const {
		if (route.require_auth.empty()) {
			return "[]";
		}
		vector<string> scopes;
		for (auto &scope : StringUtil::Split(route.require_scope, ' ')) {
			scopes.push_back(JsonString(scope));
		}
		// An empty alternative is OpenAPI's way to say optional.
		return "[{" + JsonString(route.require_auth) + ":[" + StringUtil::Join(scopes, ",") + "]}" +
		       (route.auth_optional ? ",{}]" : "]");
	}

	const QuackapiRoute &route;
	const bool problem_errors;
	const vector<string> path_params;
	const bool body_capable;
	//! Whether BODY SCHEMA, BODY TYPE or a VARIANT parameter says what the body is.
	bool described_body = false;
	QuackapiTableDescription table;
	AnswerColumns columns;
	//! The parameters that the handler's SQL names, and what the planner expects of them.
	vector<string> named_params;
	case_insensitive_map_t<LogicalType> expected_types;
};

string SecurityScheme(const QuackapiAuth &auth) {
	if (auth.kind == QuackapiAuthKind::BASIC) {
		return "{\"type\":\"http\",\"scheme\":\"basic\"}";
	}
	if (!auth.token_url.empty()) {
		return "{\"type\":\"oauth2\",\"flows\":{\"password\":{\"tokenUrl\":" + JsonString(auth.token_url) +
		       ",\"scopes\":{}}}}";
	}
	if (QuackapiAuthIsJwt(auth.kind)) {
		return "{\"type\":\"http\",\"scheme\":\"bearer\",\"bearerFormat\":\"JWT\"}";
	}
	const auto &name = !auth.header.empty() ? auth.header : !auth.query_param.empty() ? auth.query_param : auth.cookie;
	const auto place = !auth.header.empty() ? "header" : !auth.query_param.empty() ? "query" : "cookie";
	return string("{\"type\":\"apiKey\",\"in\":\"") + place + "\",\"name\":" + JsonString(name) +
	       (auth.kind == QuackapiAuthKind::HMAC
	            ? ",\"description\":\"A signature of the request body, made by the sender\"}"
	            : "}");
}

} // namespace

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
	Connection shared_con(db);
	// Routes whose tables are in each tenant's database are described from one of those.
	Connection tenant_con(db);
	QuackapiEnterTenant(tenant_con, QuackapiExampleTenantDatabase(db));

	// Each path with its operations, in the order of the routes.
	vector<std::pair<string, vector<string>>> operations;
	vector<string> job_security;
	for (auto &route : routes) {
		auto &con = QuackapiAuthHasTenants(db, route.require_auth) ? tenant_con : shared_con;
		const auto path = OasPath(route.pattern);
		auto entry = std::find_if(operations.begin(), operations.end(),
		                          [&](const std::pair<string, vector<string>> &item) { return item.first == path; });
		if (entry == operations.end()) {
			entry = operations.insert(operations.end(), {path, {}});
		}
		entry->second.push_back(JsonString(StringUtil::Lower(route.method)) + ":" +
		                        OpenApiOperation(con, route, info.problem_errors).Write());
		if (!route.async_queue.empty()) {
			const auto scheme = route.require_auth.empty() ? "{}" : "{" + JsonString(route.require_auth) + ":[]}";
			if (std::find(job_security.begin(), job_security.end(), scheme) == job_security.end()) {
				job_security.push_back(scheme);
			}
		}
	}
	vector<string> paths;
	for (auto &item : operations) {
		paths.push_back(JsonString(item.first) + ":{" + StringUtil::Join(item.second, ",") + "}");
	}
	if (!job_security.empty()) {
		paths.push_back(JobPaths("[" + StringUtil::Join(job_security, ",") + "]"));
	}
	vector<string> schemes;
	for (auto &auth : QuackapiState::Get(db).SnapshotAuths()) {
		schemes.push_back(JsonString(auth.name) + ":" + SecurityScheme(auth));
	}

	string doc =
	    "{\"openapi\":\"3.1.0\",\"info\":{\"title\":" + JsonString(info.title.empty() ? "quackapi" : info.title);
	doc += ",\"version\":" + JsonString(info.version.empty() ? "0.2.0" : info.version);
	doc += ",\"description\":" +
	       JsonString(!info.description.empty()
	                      ? info.description
	                      : "Generated from the live quackapi_routes() + quackapi_auths() registries. "
	                        "Response schemas come from Prepare() column metadata. Path params :id → {id}. "
	                        "require_auth maps to security schemes.");
	// The host the document came from, so that "Try it out" also works behind a proxy or a public name.
	doc += "},\"servers\":[{\"url\":\"/\"}],\"paths\":{" + StringUtil::Join(paths, ",") + "}";
	doc += ",\"components\":{\"securitySchemes\":{" + StringUtil::Join(schemes, ",") + "}";
	if (info.problem_errors) {
		doc += string(",\"schemas\":{\"Problem\":") + PROBLEM_SCHEMA + "}";
	}
	return QuackapiMergeJson(doc + "}}", info.openapi);
}

string QuackapiKeptDocuments::Get(DatabaseInstance &db, const string &key, const std::function<string()> &build) {
	auto &state = QuackapiState::Get(db);
	Connection con(db);
	Entry current;
	{
		std::unique_lock<std::mutex> lock(mutex);
		while (true) {
			lock.unlock();
			// Before the text is made, so that a change in the meantime makes it out of date.
			current.routes = state.LiveRoutes();
			current.auth_version = state.AuthVersion();
			current.stamp = QuackapiHandlerCache::Stamp(con);
			lock.lock();
			auto &kept = entries[key];
			// Also with a stamp that is not valid: LIFETIME bounds what it misses.
			const bool same = kept.routes == current.routes && kept.auth_version == current.auth_version &&
			                  kept.stamp.default_database == current.stamp.default_database &&
			                  kept.stamp.versions == current.stamp.versions;
			if (same && (kept.building || std::chrono::steady_clock::now() < kept.expires)) {
				return kept.text;
			}
			if (!kept.building) {
				kept.building = true;
				break;
			}
			built.wait(lock);
		}
	}
	try {
		current.text = build();
	} catch (...) {
		std::lock_guard<std::mutex> lock(mutex);
		entries[key].building = false;
		built.notify_all();
		throw;
	}
	current.expires = std::chrono::steady_clock::now() + LIFETIME;
	std::lock_guard<std::mutex> lock(mutex);
	entries[key] = current;
	built.notify_all();
	return current.text;
}

string QuackapiOpenApiDocument(DatabaseInstance &db, const QuackapiApiInfo &info) {
	const auto key = "openapi" + JsonString(info.title) + JsonString(info.version) + JsonString(info.description) +
	                 JsonString(info.openapi) + (info.problem_errors ? "problem" : "");
	return QuackapiState::Get(db).Documents().Get(db, key, [&]() { return BuildOpenApiDocument(db, info); });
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
