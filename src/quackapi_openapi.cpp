#include "quackapi_body_format.hpp"
#include "quackapi_openapi.hpp"
#include "quackapi_answer.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"

#include "quackapi_arrow.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/variant.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/query_node/select_node.hpp"

#include "quackapi_api_keys.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_handler_statuses.hpp"
#include "quackapi_row_writer.hpp"
#include "quackapi_script.hpp"
#include "quackapi_state.hpp"
#include "quackapi_returns.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <set>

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

//! The errors of FastAPI's documents, under its names. HTTPError has no name there.
constexpr const char *HTTP_ERROR = "HTTPError";
constexpr const char *VALIDATION_ERROR = "ValidationError";
constexpr const char *HTTP_VALIDATION_ERROR = "HTTPValidationError";
constexpr const char *PROBLEM = "Problem";

struct ErrorSchema {
	const char *name;
	const char *schema;
};

const ErrorSchema ERROR_SCHEMAS[] = {
    {HTTP_ERROR, R"({"type":"object","properties":{"detail":{"type":"string"}},"required":["detail"]})"},
    {VALIDATION_ERROR,
     R"({"type":"object","properties":{"loc":{"type":"array","items":{"anyOf":[{"type":"string"},{"type":"integer"}]}},)"
     R"("msg":{"type":"string"},"type":{"type":"string"},"input":{},"ctx":{"type":"object"}},)"
     R"("required":["loc","msg","type"]})"},
    {HTTP_VALIDATION_ERROR, R"({"type":"object","properties":{"detail":{"type":"array",)"
                            R"("items":{"$ref":"#/components/schemas/ValidationError"}}},"required":["detail"]})"},
    {PROBLEM, R"json({"type":"object","description":"Problem details (RFC 9457)",)json"
              R"("required":["type","title","status"],)"
              R"("properties":{"type":{"type":"string","format":"uri-reference"},"title":{"type":"string"},)"
              R"("status":{"type":"integer"},"detail":{"type":"string"},)"
              R"("instance":{"type":"string","format":"uri-reference"},)"
              R"("errors":{"type":"array","items":{"$ref":"#/components/schemas/ValidationError"}}}})"}};

//! The "components.schemas" of a document: what more than one operation describes, once.
class OasSchemas {
public:
	//! `inline_types`: for a schema that is taken out of the document, such as the arguments of an MCP tool. A type
	//! then stands where it is used, with its name as the title. `settings` is the JSON that quackapi_serve(openapi :=
	//! ...) merges into the document; the schemas in it keep their names to themselves.
	OasSchemas(bool inline_types, const string &settings) : inline_types(inline_types) {
		for (auto &error : ERROR_SCHEMAS) {
			reserved.insert(error.name);
		}
		auto document = QuackapiReadJson(settings);
		auto root = duckdb_yyjson::yyjson_doc_get_root(document.get());
		auto own = duckdb_yyjson::yyjson_obj_get(duckdb_yyjson::yyjson_obj_get(root, "components"), "schemas");
		size_t index, count;
		duckdb_yyjson::yyjson_val *key, *value;
		if (!own) {
			return;
		}
		yyjson_obj_foreach(own, index, count, key, value) {
			reserved.insert(duckdb_yyjson::yyjson_get_str(key));
		}
	}

	//! The connection's types from here on. DuckDB does not keep the name of a column's type, so it is found again by
	//! what the type consists of.
	void UseTypesOf(Connection &con) {
		current_connection = &con;
	}

	//! Only the schemas that are taken out of the document matter: what goes in and what comes out.
	bool InlineTypes() const {
		return inline_types;
	}

	//! The name that CREATE TYPE gave `type`, or "". Empty too when two types are the same but for their names.
	string NameOf(const LogicalType &type) {
		if (type.id() != LogicalTypeId::ENUM && type.id() != LogicalTypeId::STRUCT) {
			return string();
		}
		if (type.HasAlias()) {
			return type.GetAlias();
		}
		auto &names = type_names[current_connection];
		if (!names) {
			names = make_uniq<unordered_map<string, string>>(TypeNames(*current_connection));
		}
		auto entry = names->find(type.ToString());
		return entry == names->end() ? string() : entry->second;
	}

	//! A schema that the author gave a name, such as CREATE TYPE. Two types can share a name, in two schemas or in two
	//! tenants' databases: each gets its own when they differ.
	string Named(const string &type_name, string schema) {
		if (inline_types) {
			schema.pop_back();
			return schema + ",\"title\":" + JsonString(type_name) + "}";
		}
		string base;
		for (char c : type_name) {
			base += StringUtil::CharacterIsAlphaNumeric(c) || c == '.' || c == '-' ? c : '_';
		}
		for (idx_t number = 1;; number++) {
			const auto name = number == 1 ? base : base + "_" + std::to_string(number);
			if (reserved.count(name)) {
				continue;
			}
			auto entry = std::find_if(entries.begin(), entries.end(),
			                          [&](const Entry &item) { return StringUtil::CIEquals(item.first, name); });
			if (entry == entries.end()) {
				entries.emplace_back(name, std::move(schema));
				return Reference(name);
			}
			if (entry->second == schema) {
				return Reference(entry->first);
			}
		}
	}

	string Error(const string &name) {
		if (std::any_of(entries.begin(), entries.end(), [&](const Entry &item) { return item.first == name; })) {
			return Reference(name);
		}
		for (auto &error : ERROR_SCHEMAS) {
			if (name == error.name) {
				entries.emplace_back(name, error.schema);
			}
		}
		if (name != HTTP_ERROR && name != VALIDATION_ERROR) {
			Error(VALIDATION_ERROR);
		}
		return Reference(name);
	}

	//! BODY SCHEMA. Its local references are about the schema itself, so one that has any becomes a component, where
	//! they can still say so.
	string BodySchema(const string &route, const string &schema) {
		const string local = "\"$ref\":\"#";
		if (inline_types || !StringUtil::Contains(schema, "\"$ref\"") || StringUtil::Contains(schema, "\"$id\"")) {
			return schema;
		}
		auto document = QuackapiReadJson(schema);
		auto text = document ? QuackapiWriteJson(duckdb_yyjson::yyjson_doc_get_root(document.get())) : string();
		if (!StringUtil::Contains(text, local)) {
			return schema;
		}
		const auto reference = Named(route + "_body", "{}");
		auto &entry = entries.back();
		entry.second = StringUtil::Replace(text, local, local + "/components/schemas/" + entry.first);
		return reference;
	}

	//! The value of "schemas". Empty without any.
	string Json() const {
		vector<string> result;
		for (auto &entry : entries) {
			result.push_back(JsonString(entry.first) + ":" + entry.second);
		}
		return result.empty() ? string() : "{" + StringUtil::Join(result, ",") + "}";
	}

private:
	using Entry = std::pair<string, string>;

	static string Reference(const string &name) {
		return R"({"$ref":"#/components/schemas/)" + name + "\"}";
	}

	//! The ENUM and STRUCT types in the databases that the connection looks in, by what they consist of.
	static unordered_map<string, string> TypeNames(Connection &con) {
		unordered_map<string, string> names;
		auto &context = *con.context;
		context.RunFunctionInTransaction([&]() {
			vector<Identifier> databases;
			for (auto &path : ClientData::Get(context).catalog_search_path->Get()) {
				if (std::find(databases.begin(), databases.end(), path.GetCatalog()) == databases.end()) {
					databases.push_back(path.GetCatalog());
				}
			}
			for (auto &database : databases) {
				auto catalog = Catalog::GetCatalogEntry(context, database);
				if (!catalog || !catalog->IsDuckCatalog() || catalog->IsSystemCatalog()) {
					continue;
				}
				for (auto &schema : catalog->GetSchemas(context)) {
					schema.get().Scan(context, CatalogType::TYPE_ENTRY, [&](CatalogEntry &entry) {
						if (entry.internal || entry.type != CatalogType::TYPE_ENTRY) {
							return;
						}
						auto type = entry.Cast<TypeCatalogEntry>().user_type;
						if (type.id() != LogicalTypeId::ENUM && type.id() != LogicalTypeId::STRUCT) {
							return;
						}
						const auto &name = entry.name.GetIdentifierName();
						auto added = names.emplace(type.WithAlias(string()).ToString(), name);
						if (!added.second && added.first->second != name) {
							added.first->second.clear();
						}
					});
				}
			}
		});
		return names;
	}

	const bool inline_types;
	unordered_map<Connection *, unique_ptr<unordered_map<string, string>>> type_names;
	Connection *current_connection = nullptr;
	case_insensitive_set_t reserved;
	vector<Entry> entries;
};

string UnnamedTypeToOas(const LogicalType &type, OasSchemas &schemas, bool null_inside);

//! DuckDB LogicalType → OpenAPI 3.1 schema fragment (JSON object body). What is inside a list, a struct or a map can be
//! null, in an answer and in a request: DuckDB has no type that says otherwise.
string DuckTypeToOas(const LogicalType &type, OasSchemas &schemas) {
	auto schema = UnnamedTypeToOas(type, schemas, true);
	const auto name = schemas.NameOf(type);
	return name.empty() ? schema : schemas.Named(name, std::move(schema));
}

string UnnamedTypeToOas(const LogicalType &type, OasSchemas &schemas, bool null_inside) {
	auto inside = [&](const LogicalType &child) {
		auto schema = DuckTypeToOas(child, schemas);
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

string ParamTypeToOas(const LogicalType &type, OasSchemas &schemas) {
	// Path/query params are always strings on the wire; surface concrete types when known.
	if (type.id() == LogicalTypeId::UNKNOWN || (type.id() == LogicalTypeId::VARCHAR && !type.IsJSONType())) {
		return "{\"type\":\"string\"}";
	}
	return DuckTypeToOas(type, schemas);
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
string TableFieldsToOas(const vector<QuackapiTableField> &fields, bool is_body, OasSchemas &schemas) {
	vector<string> properties, required;
	for (auto &field : fields) {
		auto schema = DuckTypeToOas(field.type, schemas);
		if (field.nullable) {
			schema = OrNull(schema);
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

//! "requestBody":{...}, for the member list of an operation. `media_types` is the finished "content".
string RequestBodyOas(bool required, const string &media_types, const string &description = string()) {
	return "\"requestBody\":{\"required\":" + string(required ? "true" : "false") +
	       (description.empty() ? string() : ",\"description\":" + JsonString(description)) + ",\"content\":{" +
	       media_types + "}},";
}

string MediaTypeOas(const string &content_type, const string &schema) {
	return JsonString(content_type) + ":{\"schema\":" + schema + "}";
}

//! What an operation can answer, one entry per status.
class OasResponses {
public:
	//! Without a media type the answer has no body. Two answers can share a status: their descriptions are joined, and
	//! either body is allowed.
	void Add(const string &status, const string &description, const string &media_type = string(),
	         const string &schema = string()) {
		auto entry = std::find_if(entries.begin(), entries.end(), [&](const Entry &e) { return e.status == status; });
		if (entry == entries.end()) {
			entries.push_back({status, description, {}, {}});
			entry = entries.end() - 1;
		} else if (!StringUtil::Contains(entry->description, description)) {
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

	//! A header of an answer that was added. `type` is a JSON type.
	void AddHeader(const string &status, const string &name, const string &type) {
		for (auto &entry : entries) {
			auto header = JsonString(name) + ":{\"schema\":{\"type\":" + JsonString(type) + "}}";
			if (entry.status == status && !ListContains(entry.headers, header)) {
				entry.headers.push_back(std::move(header));
			}
		}
	}

	//! The body of answer `from` with another status.
	void Copy(const string &from, const string &to, const string &description) {
		const auto entry =
		    std::find_if(entries.begin(), entries.end(), [&](const Entry &e) { return e.status == from; });
		const auto bodies = entry->bodies;
		Add(to, description);
		for (auto &body : bodies) {
			Add(to, description, body.first, body.second);
		}
	}

	//! The value of "responses".
	string Json() const {
		vector<string> result;
		for (auto &entry : entries) {
			vector<string> content;
			for (auto &body : entry.bodies) {
				content.push_back(MediaTypeOas(body.first, body.second));
			}
			result.push_back(
			    JsonString(entry.status) + ":{\"description\":" + JsonString(entry.description) +
			    (entry.headers.empty() ? "" : ",\"headers\":{" + StringUtil::Join(entry.headers, ",") + "}") +
			    (content.empty() ? "" : ",\"content\":{" + StringUtil::Join(content, ",") + "}") + "}");
		}
		return "{" + StringUtil::Join(result, ",") + "}";
	}

private:
	struct Entry {
		string status;
		string description;
		vector<std::pair<string, string>> bodies;
		vector<string> headers;
	};
	vector<Entry> entries;
};

//! What BODY TYPE describes. Any value, when a type that it names was dropped.
string BodyTypeToOas(Connection &con, const string &body_type, OasSchemas &schemas) {
	try {
		const auto sql_type = QuackapiBodySqlType(con, body_type);
		LogicalType type;
		con.context->RunFunctionInTransaction([&]() { type = TransformStringToLogicalType(sql_type, *con.context); });
		// A field of the body itself has to have a value.
		return UnnamedTypeToOas(type, schemas, false);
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
string DefaultJson(const QuackapiParamSpec &spec, const LogicalType &type, bool text_wire) {
	if (spec.default_is_null) {
		return "null";
	}
	if (type.id() == LogicalTypeId::VARIANT) {
		auto value = VariantDefaultJson(spec);
		// Outside a body every value is text.
		return text_wire && !value.empty() && value[0] != '"' ? JsonString(value) : value;
	}
	if (type.IsJSONType() && !text_wire && QuackapiIsJson(spec.default_raw)) {
		return spec.default_raw;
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
	return text_wire || lengths ? "{\"type\":\"string\"}" : "{}";
}

//! The schema of a parameter. `text_wire`: it arrives as text (path, query, header, cookie), not as a JSON value.
string ParamSchema(LogicalType type, const QuackapiParamSpec *spec, bool text_wire, OasSchemas &schemas) {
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
		auto schema =
		    "{\"type\":\"array\",\"items\":" + ParamSchema(ListType::GetChildType(type), &element, text_wire, schemas);
		auto value = Value(spec->default_raw).DefaultTryCastAs(type);
		const bool null_default = spec->has_default && spec->default_is_null;
		if (null_default) {
			AppendOasProperty(schema, "default", "null");
		} else if (spec->has_default && value) {
			AppendOasProperty(schema, "default", QuackapiValueToJson(*value));
		}
		AppendItemLimits(schema, *spec);
		schema += "}";
		return null_default ? OrNull(schema) : schema;
	}
	const bool variant = type.id() == LogicalTypeId::VARIANT;
	// JSON in a query, header or form is text that spells it. In a JSON body it is any value.
	auto schema = variant                          ? VariantToOas(spec, text_wire)
	              : text_wire && type.IsJSONType() ? ParamTypeToOas(LogicalType::VARCHAR, schemas)
	                                               : ParamTypeToOas(type, schemas);
	if (!spec) {
		return schema;
	}
	const bool possible = schema != NOTHING_SCHEMA;
	schema.pop_back();
	if (possible) {
		AppendValueLimits(schema, *spec);
	}
	if (spec->has_default) {
		if (spec->default_is_null) {
			schema = OrNull(schema + "}");
			schema.pop_back();
		}
		auto value = DefaultJson(*spec, type, text_wire);
		if (!value.empty()) {
			AppendOasProperty(schema, "default", value);
		}
	}
	return schema + "}";
}

} // namespace

//! What a route with ASYNC answers, and GET /jobs/<id> for as long as the job is queued or running.
static const char *const JOB_ACCEPTED_SCHEMA =
    R"({"type":"object","properties":{"job_id":{"type":"string"},"status":{"type":"string"},"status_url":{"type":"string"}}})";

namespace {

//! What the operations of one document share.
struct OasDocument {
	OasDocument(DatabaseInstance &db, const QuackapiApiInfo &info, bool inline_types)
	    : state(QuackapiState::Get(db)), problem_errors(info.problem_errors), schemas(inline_types, info.openapi) {
	}

	//! Whether an API key of the scheme has a quota.
	bool HasQuota(const QuackapiAuth &auth) {
		if (auth.kind != QuackapiAuthKind::API_KEY) {
			return false;
		}
		if (!quotas_known) {
			quotas_known = true;
			for (auto &key : state.ApiKeys().Snapshot()) {
				if (key.quota_period != QuackapiQuotaPeriod::NONE && key.revoked_at == 0) {
					quota_schemes.insert(key.auth_name);
				}
			}
		}
		return quota_schemes.count(auth.name) > 0;
	}

	//! An error that quackapi answers, in the server's error format. `schema` is its body in the other format, by name
	//! or as JSON.
	void AddError(OasResponses &responses, const string &status, const string &description,
	              const string &schema = HTTP_ERROR) {
		QuackapiErrorHandler handler;
		if (status != "default" && state.FindErrorHandler(std::stoi(status), handler)) {
			// CREATE ERROR HANDLER writes a body of its own.
			responses.Add(status, description);
		} else if (problem_errors) {
			responses.Add(status, description, "application/problem+json", schemas.Error(PROBLEM));
		} else {
			responses.Add(status, description, "application/json", schema[0] == '{' ? schema : schemas.Error(schema));
		}
	}

	QuackapiState &state;
	const bool problem_errors;
	OasSchemas schemas;

private:
	//! The API key schemes with a key that has a quota.
	case_insensitive_set_t quota_schemes;
	bool quotas_known = false;
};

//! GET /jobs/{job_id} and GET /jobs/{job_id}/result, which exist once a route has ASYNC. `security` lists the schemes
//! of those routes; a job answers to the one of its route.
string JobPaths(OasDocument &document, const string &security, bool sign_in, vector<string> &operation_ids) {
	static const char *const PARAMETER =
	    R"("parameters":[{"name":"job_id","in":"path","required":true,"schema":{"type":"string"}}])";
	const auto operation = [&](const string &method, const string &name, const string &summary,
	                           OasResponses &responses) {
		if (sign_in) {
			document.AddError(responses, "401", "Not signed in, or the credential is refused");
			responses.AddHeader("401", "WWW-Authenticate", "string");
		}
		document.AddError(responses, "404", "No such job, or another caller's");
		// A route can have this name too.
		auto id = name;
		for (idx_t number = 2; ListContains(operation_ids, id); number++) {
			id = name + "_" + std::to_string(number);
		}
		operation_ids.push_back(id);
		return "\"" + method + "\":{\"operationId\":" + JsonString(id) + ",\"summary\":" + JsonString(summary) + "," +
		       PARAMETER + ",\"responses\":" + responses.Json() + ",\"security\":" + security + "}";
	};
	const string job =
	    R"({"type":"object","properties":{"job_id":{"type":"string"},"route":{"type":"string"},)"
	    R"("status":{"type":"string","enum":["queued","running","done","failed"]},"attempts":{"type":"integer"},)"
	    R"("created_at":{"type":"string","format":"date-time"},"finished_at":{"type":["string","null"],"format":"date-time"},"status_url":{"type":"string"},)"
	    R"("progress":{"type":"number"},"message":{"type":"string"},"error":{"type":"object"},"response_status":{"type":"integer"},"result_url":{"type":"string"},)"
	    R"("result":{}}})";
	OasResponses status, cancelled, result;
	status.Add("200", "The job", "application/json", job);
	cancelled.Add("200", "The job, which is now failed", "application/json", job);
	document.AddError(cancelled, "409", "The job had ended");
	result.Add("200", "The route's own answer, with its own status");
	result.Add("202", "Not finished; try again after Retry-After seconds", "application/json", JOB_ACCEPTED_SCHEMA);
	result.AddHeader("202", "Retry-After", "integer");
	return "\"/jobs/{job_id}\":{" + operation("get", "job_status", "How a background job is doing", status) + "," +
	       operation("delete", "cancel_job", "Cancels a background job that has not ended", cancelled) +
	       "},\"/jobs/{job_id}/result\":{" + operation("get", "job_result", "The answer of a background job", result) +
	       "}";
}

//! The columns of an answer, without the ones that shape it (status, headers, ...).
struct AnswerColumns {
	vector<string> names;
	vector<LogicalType> types;
	//! The author promised with RETURNS that the column always has a value. DuckDB does not say which columns can be
	//! NULL, so any other can.
	vector<bool> not_null;
	//! False for a handler that is the request's SQL, or that cannot be planned right now.
	bool known = false;
	//! One of the ones left out is response_status.
	bool sets_status = false;

	void Add(const string &name, const LogicalType &type, bool has_value = false) {
		known = true;
		sets_status = sets_status || StringUtil::CIEquals(name, "response_status");
		if (!QuackapiControlColumns::IsControl(name)) {
			names.push_back(name);
			types.push_back(type);
			not_null.push_back(has_value);
		}
	}
};

//! Writes the OpenAPI operation of one route.
class OpenApiOperation {
public:
	OpenApiOperation(Connection &con, const QuackapiRoute &route, OasDocument &document)
	    : route(route), document(document), schemas(document.schemas), path_params(PathParamNames(route.pattern)),
	      body_capable(QuackapiMethodHasBody(route.method) || !route.body_schema.empty() || !route.body_type.empty()) {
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
		const auto body = RequestBody();
		const auto parameters = Parameters();
		result += body + "\"parameters\":[" + StringUtil::Join(parameters, ",") +
		          "],\"responses\":" + Responses(!body.empty() || !parameters.empty()).Json() +
		          ",\"security\":" + Security() + "}";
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
		if (route.body_rows) {
			QuackapiSetRequestBody(con, route, nullptr);
		}
		if (!route.body_type.empty()) {
			body_type_schema = BodyTypeToOas(con, route.body_type, schemas);
		}
		if (QuackapiScript::Is(route.handler_sql)) {
			try {
				auto description = QuackapiDescribeScript(con, QuackapiScript::Parse(route.handler_sql),
				                                          QuackapiDeclaredParams(con, route));
				names = std::move(description.names);
				types = std::move(description.types);
				expected_types = std::move(description.expected_types);
				planned = true;
				writes = QuackapiScript::Parse(route.handler_sql).changes_data;
				for (auto &entry : description.named_parameters) {
					named_params.push_back(entry.first.GetIdentifierName());
				}
			} catch (std::exception &) {
				// Like a statement that no longer plans: the route stays in the document without its columns.
			}
		} else {
			auto prepared = con.Prepare(exec_route ? "SELECT $" + exec_param + "::VARCHAR" : route.handler_sql);
			if (!prepared->HasError()) {
				planned = true;
				const auto statement = prepared->GetStatementType();
				writes = statement == StatementType::INSERT_STATEMENT || statement == StatementType::UPDATE_STATEMENT ||
				         statement == StatementType::DELETE_STATEMENT ||
				         statement == StatementType::MERGE_INTO_STATEMENT;
				if (!exec_route) {
					try {
						auto answer = QuackapiDescribeAnswer(con, route, *prepared);
						names = std::move(answer.names);
						types = std::move(answer.types);
						RecoverAlias(names);
					} catch (std::exception &) {
						// A type that BODY TYPE names was dropped. The route stays in the document without its columns.
					}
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
		if (!route.table_api) {
			// One that the handler does not use is still checked.
			for (auto &spec : route.params) {
				if (!ListContains(named_params, spec.name)) {
					named_params.push_back(spec.name);
				}
			}
		}
		SortParameters();
		if (!route.returns.empty()) {
			// What the author promised, also where the columns depend on the request.
			for (auto &column : route.returns) {
				columns.Add(column.name, column.type, column.not_null);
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

	//! Whether this is $body, the body as it was sent. PARAM body is a field of that name.
	bool IsWholeBody(const string &name) const {
		return !FindSpec(name) && (body_capable || route.body_blob || route.method == "DELETE") &&
		       StringUtil::CIEquals(name, "body");
	}

	bool UsesWholeBody() const {
		return IsWholeBody("body") && ListContains(named_params, "body");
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
			result.push_back(Parameter(name, "path", true, ParamNotes(spec, string()),
			                           ParamSchema(ExpectedType(name), spec, true, schemas)));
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
			                           ParamSchema(ExpectedType(name), spec, true, schemas)));
		}
		for (auto &field : table.query) {
			result.push_back(Parameter(field.name, "query", false, ",\"description\":" + JsonString(field.description),
			                           DuckTypeToOas(field.type, schemas)));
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
			return RequestBodyOas(true, MediaTypeOas("application/json", TableFieldsToOas(table.body, true, schemas)));
		}
		if (route.body_rows) {
			const auto formats = QuackapiBodyFormats(route);
			const bool arrow_only = formats.size() == 1 && formats[0] == QuackapiBodyFormat::ARROW;
			const auto content = StringUtil::Join(formats, ",", [](QuackapiBodyFormat format) {
				const bool text = format == QuackapiBodyFormat::CSV || format == QuackapiBodyFormat::NDJSON;
				return MediaTypeOas(QuackapiBodyMediaType(format), text ? string("{\"type\":\"string\"}") : BINARY);
			});
			return RequestBodyOas(
			    true, content,
			    (arrow_only ? "The rows as an Arrow IPC stream or file" : "The rows") +
			        (route.body_columns.empty() ? string() : ", with the columns " + route.body_columns));
		}
		if (route.body_blob) {
			return RequestBodyOas(true, MediaTypeOas("application/octet-stream", BINARY));
		}
		if (described_body) {
			return DescribedBody();
		}
		auto fields = ClientParameters(true);
		if (!fields.empty()) {
			return FieldsBody(fields);
		}
		return UsesWholeBody() ? RequestBodyOas(true, MediaTypeOas("application/json", "{}")) : string();
	}

	//! A body that BODY SCHEMA, BODY TYPE or VARIANT parameters describe.
	string DescribedBody() const {
		vector<string> parts;
		if (!route.body_schema.empty()) {
			parts.push_back(schemas.BodySchema(route.name, route.body_schema));
		}
		if (!route.body_type.empty()) {
			// BODY TYPE is DuckDB's native json_transform structure. Project its
			// STRUCT/LIST/scalar shape and retain the exact declaration for
			// DuckDB-aware clients.
			parts.push_back(body_type_schema);
			if (parts.size() == 2) {
				parts = {"{\"allOf\":[" + StringUtil::Join(parts, ",") + "]}"};
			}
			parts[0].pop_back();
			AppendOasProperty(parts[0], "x-duckdb-json-transform", JsonString(route.body_type));
			parts[0] += "}";
		}
		const bool declared = !parts.empty();

		vector<string> properties, required;
		bool has_required = false;
		for (auto &spec : route.params) {
			if (!IsVariantBodyField(&spec)) {
				continue;
			}
			properties.push_back(JsonString(spec.name) + ":" +
			                     ParamSchema(LogicalType::VARIANT(), &spec, false, schemas));
			if (!spec.has_default) {
				has_required = true;
				if (HasNumericParamBounds(spec)) {
					required.push_back(JsonString(spec.name));
				}
			}
		}
		string description;
		if (!properties.empty()) {
			parts.push_back(ObjectToOas(properties, required));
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
		const auto schema = parts.size() == 1 ? parts[0] : "{\"allOf\":[" + StringUtil::Join(parts, ",") + "]}";
		return RequestBodyOas(declared || !required.empty(), MediaTypeOas("application/json", schema), description);
	}

	//! A body that nothing describes, from the fields that the handler reads. A form can send simple ones too, which
	//! the document does not say: client generators make one function for each kind of body, and some make broken ones.
	string FieldsBody(const vector<string> &fields) const {
		vector<string> properties, required;
		bool uploads = false;
		for (auto &field : fields) {
			auto spec = FindSpec(field);
			uploads = uploads || (spec && QuackapiIsUpload(*spec));
			auto schema = ParamSchema(ExpectedType(field), spec, false, schemas);
			auto notes = ParamNotes(spec, string());
			if (!notes.empty() && schema.size() > 2) {
				schema.insert(schema.size() - 1, notes);
			}
			properties.push_back(JsonString(field) + ":" + schema);
			if (!spec || !spec->has_default) {
				required.push_back(JsonString(field));
			}
		}
		return RequestBodyOas(
		    !required.empty() || UsesWholeBody(),
		    MediaTypeOas(uploads ? "multipart/form-data" : "application/json", ObjectToOas(properties, required)));
	}

	//! The answer of a request that went well.
	void AddAnswer(OasResponses &responses) const {
		const auto status = std::to_string(route.status);
		const auto format = StringUtil::Lower(route.response_format);
		const bool one_row = StringUtil::Lower(route.response_envelope) == "object";
		auto rows = [&](const string &row) {
			return one_row ? row : "{\"type\":\"array\",\"items\":" + row + "}";
		};
		if (route.status == 204 || route.status == 304) {
			responses.Add(status, route.table_api ? "Deleted" : "Successful response, without a body");
			return;
		}
		if (route.table_api) {
			responses.Add(status, one_row ? "The row" : "The rows", "application/json",
			              rows(TableFieldsToOas(table.columns, false, schemas)));
			return;
		}
		if (format == "sse") {
			responses.Add(status, "Server-sent events, one for each row", "text/event-stream", "{\"type\":\"string\"}");
			return;
		}
		if (format == "binary") {
			responses.Add(status, "Raw binary body; the handler may provide a different content_type",
			              "application/octet-stream", "{\"type\":\"string\",\"format\":\"binary\"}");
			return;
		}
		const auto mode = ResponseModeFor(columns.names);
		if (mode == ResponseMode::HTML && format != "parquet") {
			responses.Add(status, "HTML response", "text/html",
			              "{\"type\":\"string\",\"description\":\"Raw HTML body (single-column handler AS html)\"}");
			return;
		}
		if (mode == ResponseMode::TEXT && format != "parquet") {
			responses.Add(status, "Plain text response", "text/plain",
			              "{\"type\":\"string\",\"description\":\"Raw text body (single-column handler AS text)\"}");
			return;
		}
		if (format == "arrow" || format == "arrows" || format == "parquet") {
			responses.Add(status, "Binary tabular response",
			              format == "parquet" ? "application/vnd.apache.parquet"
			                                  : "application/vnd.apache.arrow.stream",
			              "{\"type\":\"string\",\"format\":\"binary\"}");
			return;
		}
		if (format == "csv" || format == "ndjson") {
			responses.Add(status, "Tabular text response", format == "csv" ? "text/csv" : "application/x-ndjson",
			              "{\"type\":\"string\"}");
			return;
		}
		if (columns.known && columns.names.empty()) {
			responses.Add(status, "Empty body (redirect / Set-Cookie control columns only)");
			return;
		}
		vector<string> properties, required;
		for (idx_t i = 0; i < columns.names.size(); i++) {
			// Every row has every column; one without a value is null.
			required.push_back(JsonString(columns.names[i]));
			const auto type = DuckTypeToOas(columns.types[i], schemas);
			properties.push_back(required.back() + ":" + (columns.not_null[i] ? type : OrNull(type)));
		}
		const auto row = columns.known ? ObjectToOas(properties, required) : string("{\"type\":\"object\"}");
		// Without EMPTY STATUS, an answer without a row is null.
		responses.Add(status,
		              one_row ? "Successful response (JSON object — single row)"
		                      : "Successful response (JSON array of row objects)",
		              "application/json", rows(one_row && route.empty_status == 0 ? OrNull(row) : row));
	}

	//! The answer of a request whose handler gives no row, for a route with EMPTY STATUS.
	void AddEmptyAnswer(OasResponses &responses) const {
		const auto status = std::to_string(route.empty_status);
		const string description = "Empty result set (EMPTY STATUS)";
		if (route.empty_status == 204 || route.empty_status == 304) {
			responses.Add(status, description);
		} else if (!route.empty_body.empty()) {
			// A BODY of its own may have any shape.
			responses.Add(status, description, "application/json", "{}");
		} else if (route.empty_status >= 400) {
			document.AddError(responses, status, description);
		} else {
			responses.Add(status, description, "application/json", schemas.Error(HTTP_ERROR));
		}
	}

	//! The answers of authentication and of the limits, which come before anything else.
	void AddRefusals(OasResponses &responses) const {
		QuackapiAuth auth;
		const bool known = document.state.GetAuth(route.require_auth, auth);
		if (!route.require_auth.empty()) {
			document.AddError(responses, "401",
			                  route.auth_optional ? "The credential is refused"
			                                      : "Not signed in, or the credential is refused");
			if (known && auth.kind != QuackapiAuthKind::HMAC) {
				responses.AddHeader("401", "WWW-Authenticate", "string");
			}
			if (!route.require_scope.empty()) {
				document.AddError(responses, "403", "Needs the scope " + route.require_scope);
				responses.AddHeader("403", "WWW-Authenticate", "string");
			}
			if (!auth.tenant_claim.empty()) {
				document.AddError(responses, "403", "No database for this account");
			}
			if (!auth.cookie.empty() && route.method != "GET" && route.method != "HEAD") {
				document.AddError(responses, "403", "The cookie came with a request from another site");
			}
		}
		if (route.rate_limit_n > 0 && route.rate_limit_per_sec > 0) {
			document.AddError(responses, "429",
			                  "More than " + std::to_string(route.rate_limit_n) + " requests in " +
			                      std::to_string(route.rate_limit_per_sec) + " seconds");
		}
		if (known && document.HasQuota(auth)) {
			document.AddError(responses, "429", "The API key's quota is used up");
		}
		responses.AddHeader("429", "Retry-After", "integer");
	}

	//! What the request itself can have wrong, and what a write can run into.
	void AddRequestErrors(OasResponses &responses, bool has_input) const {
		if (route.max_request_bytes > 0) {
			document.AddError(responses, "413",
			                  "The body is larger than " + std::to_string(route.max_request_bytes) + " bytes");
		}
		if (route.body_blob || route.body_rows || QuackapiRouteReceivesFiles(route)) {
			document.AddError(responses, "415", "The body has another Content-Type", HTTP_VALIDATION_ERROR);
		}
		// Like FastAPI, not where there is nothing to validate.
		if (has_input || writes || route.forbid_extra || !planned) {
			document.AddError(responses, "422", "Validation error", HTTP_VALIDATION_ERROR);
		}
		if (route.table_api && QuackapiTableRouteWrites(*route.table_api)) {
			document.AddError(responses, "403", "A row access or masking policy denies the write");
			document.AddError(responses, "409",
			                  "Another row has the same unique value, another table refers to the row, or other "
			                  "requests kept writing it");
		} else if (writes && route.async_queue.empty()) {
			document.AddError(responses, "409", "The write conflicts with another row or request");
		}
		if (!route.idempotency_header.empty()) {
			const auto key = "this " + route.idempotency_header;
			document.AddError(responses, "400",
			                  route.idempotency_header + (route.idempotency_required ? " is missing or" : " is") +
			                      " not one value of 1 to 255 characters");
			document.AddError(responses, "409",
			                  "The first request with " + key + " is still running, or its outcome is not known");
			responses.AddHeader("409", "Retry-After", "integer");
			document.AddError(responses, "422", "Another request had " + key);
		}
	}

	//! The statuses that the handler gives itself: quackapi_error(...), and the column response_status.
	void AddHandlerStatuses(OasResponses &responses) const {
		if (route.table_api || !planned) {
			return;
		}
		const auto statuses = QuackapiReadHandlerStatuses(
		    QuackapiScript::Is(route.handler_sql) ? QuackapiScript::Body(route.handler_sql) : route.handler_sql,
		    columns.sets_status);
		static const char *const ANY_DETAIL = R"({"type":"object","properties":{"detail":{}},"required":["detail"]})";
		for (auto &refusal : statuses.refusals) {
			document.AddError(responses, std::to_string(refusal.status),
			                  refusal.message.empty() ? "Refused by the handler" : refusal.message,
			                  refusal.text ? HTTP_ERROR : ANY_DETAIL);
		}
		if (statuses.other_refusals && !document.problem_errors) {
			document.AddError(responses, "default", "Refused by the handler", ANY_DETAIL);
		}
		const auto own = std::to_string(route.status);
		for (auto status : statuses.chosen) {
			if (status == 204 || status == 304) {
				responses.Add(std::to_string(status), "Without a body");
			} else if (status != route.status) {
				responses.Copy(own, std::to_string(status), "Answered by the handler");
			}
		}
		if (statuses.other_chosen) {
			responses.Copy(own, "default", "Answered by the handler, with a status of its choice");
		}
	}

	OasResponses Responses(bool has_input) const {
		OasResponses responses;
		if (!route.async_queue.empty()) {
			responses.Add("202", "Accepted as a background job. The answer will be at /jobs/{job_id}/result",
			              "application/json", JOB_ACCEPTED_SCHEMA);
			responses.AddHeader("202", "Location", "string");
		} else {
			AddAnswer(responses);
			if (!route.page_keys.empty()) {
				responses.AddHeader(std::to_string(route.status), "Link", "string");
			}
			if (schemas.InlineTypes()) {
				return responses;
			}
			AddHandlerStatuses(responses);
			if (route.empty_status != 0) {
				AddEmptyAnswer(responses);
			}
		}
		AddRefusals(responses);
		AddRequestErrors(responses, has_input);
		if (document.problem_errors) {
			document.AddError(responses, "default", "Any other error");
		}
		return responses;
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
	OasDocument &document;
	OasSchemas &schemas;
	const vector<string> path_params;
	const bool body_capable;
	//! Whether BODY SCHEMA, BODY TYPE or a VARIANT parameter says what the body is.
	bool described_body = false;
	QuackapiTableDescription table;
	AnswerColumns columns;
	//! DuckDB could plan the handler.
	bool planned = false;
	//! The handler is an INSERT, UPDATE, DELETE or MERGE, or has one.
	bool writes = false;
	//! What BODY TYPE describes, empty without one.
	string body_type_schema;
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
	return BuildOpenApiDocument(db, shown, info, false);
}

string BuildOpenApiDocument(DatabaseInstance &db, const vector<QuackapiRoute> &routes, const QuackapiApiInfo &info,
                            bool inline_types) {
	OasDocument document(db, info, inline_types);
	Connection shared_con(db);
	// Routes whose tables are in each tenant's database are described from one of those.
	Connection tenant_con(db);
	QuackapiEnterTenant(tenant_con, QuackapiExampleTenantDatabase(db));

	// Each path with its operations, in the order of the routes.
	vector<std::pair<string, vector<string>>> operations;
	vector<string> job_security;
	vector<string> operation_ids;
	bool jobs_need_sign_in = false;
	for (auto &route : routes) {
		operation_ids.push_back(route.name);
		auto &con = QuackapiAuthHasTenants(db, route.require_auth) ? tenant_con : shared_con;
		document.schemas.UseTypesOf(con);
		const auto path = OasPath(route.pattern);
		auto entry = std::find_if(operations.begin(), operations.end(),
		                          [&](const std::pair<string, vector<string>> &item) { return item.first == path; });
		if (entry == operations.end()) {
			entry = operations.insert(operations.end(), {path, {}});
		}
		entry->second.push_back(JsonString(StringUtil::Lower(route.method)) + ":" +
		                        OpenApiOperation(con, route, document).Write());
		if (!route.async_queue.empty()) {
			jobs_need_sign_in = jobs_need_sign_in || !route.require_auth.empty();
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
		paths.push_back(
		    JobPaths(document, "[" + StringUtil::Join(job_security, ",") + "]", jobs_need_sign_in, operation_ids));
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
	const auto schemas = document.schemas.Json();
	if (!schemas.empty()) {
		doc += ",\"schemas\":" + schemas;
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
			current.described_version = state.DescribedVersion();
			current.stamp = QuackapiHandlerCache::Stamp(con);
			lock.lock();
			auto &kept = entries[key];
			// Also with a stamp that is not valid: LIFETIME bounds what it misses.
			const bool same = kept.routes == current.routes && kept.described_version == current.described_version &&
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

//! What else the description depends on: the error handlers, and the schemes with a key that has a quota.
static string OtherDefinitions(DatabaseInstance &db) {
	auto &state = QuackapiState::Get(db);
	string result;
	for (auto &handler : state.SnapshotErrorHandlers()) {
		result += " " + handler.name;
	}
	std::set<string> quotas;
	for (auto &key : state.ApiKeys().Snapshot()) {
		if (key.quota_period != QuackapiQuotaPeriod::NONE && key.revoked_at == 0) {
			quotas.insert(JsonString(key.auth_name));
		}
	}
	for (auto &scheme : quotas) {
		result += scheme;
	}
	return result;
}

string QuackapiOpenApiDocument(DatabaseInstance &db, const QuackapiApiInfo &info) {
	const auto key = "openapi" + JsonString(info.title) + JsonString(info.version) + JsonString(info.description) +
	                 JsonString(info.openapi) + (info.problem_errors ? "problem" : "") + OtherDefinitions(db);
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
