#include "quackapi_openapi_client.hpp"

#include <functional>
#include <set>

#include "duckdb/common/exception.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"

namespace duckdb {

namespace {

using namespace duckdb_yyjson; // NOLINT

//! yyjson_obj_foreach computes an address before it asks whether there is an object.
yyjson_val *ObjectOrEmpty(yyjson_val *value) {
	static const auto empty = yyjson_read("{}", 2, 0);
	return yyjson_is_obj(value) ? value : yyjson_doc_get_root(empty);
}

constexpr int MAX_REFERENCES = 20;
//! Schemas and fields looked at for one operation. References to each other can make a small document endless.
constexpr idx_t MAX_SCHEMAS = 100000;
//! All statements and descriptions together. Many paths can refer to one long description. GitHub's document needs 2
//! MB.
constexpr idx_t MAX_WRITTEN_BYTES = 64 * 1024 * 1024;
//! No server takes a longer address.
constexpr idx_t MAX_ADDRESS = 8192;

//! Why an operation gets no macro.
struct CannotCall {
	string reason;
};

//! Every text of the document that becomes part of a statement goes through here or through SafeName.
string Literal(const string &text) {
	if (text.find('\0') != string::npos) {
		throw CannotCall {"a name in the document has a NUL character"};
	}
	return QuackapiQuoteLiteral(text);
}

//! Letters, digits and underscores, with a letter or an underscore first.
string SafeName(const string &text) {
	string name;
	for (auto c : text) {
		if (StringUtil::CharacterIsAlphaNumeric(c)) {
			name += c;
		} else if (!name.empty() && name.back() != '_') {
			name += '_';
		}
	}
	while (!name.empty() && name.back() == '_') {
		name.pop_back();
	}
	if (name.empty() || StringUtil::CharacterIsDigit(name[0])) {
		name = "_" + name;
	}
	return name;
}

//! Names in lower case, each with the number that was last put behind it.
using taken_names_t = unordered_map<string, idx_t>;

//! `name`, or name_2, name_3, … when it is taken.
string TakeName(taken_names_t &taken, const string &name) {
	auto free_name = name;
	while (!taken.emplace(StringUtil::Lower(free_name), 1).second) {
		free_name = name + "_" + std::to_string(++taken[StringUtil::Lower(name)]);
	}
	return free_name;
}

enum class Place : uint8_t { PATH, QUERY, HEADER, BODY };

struct Argument {
	string column;    //! The macro's argument, quoted
	string wire_name; //! What the other service calls it
	Place place;
	bool required = false;
	bool list = false;
	bool json = false; //! A parameter that is sent as JSON, or a body field that is an object
	string separator;  //! Between the elements of a list; empty: the name is repeated
};

struct Operation {
	string name;
	string method;
	string path;
	string summary;
	Value note = Value(LogicalType::VARCHAR);
	Value statement = Value(LogicalType::VARCHAR);
};

class Generator {
public:
	Generator(ClientContext &context_p, const string &document_p, const string &schema_p, const Value &base_url_p,
	          const Value &auth_p)
	    : document(QuackapiReadJson(document_p)), schema(schema_p), context(context_p) {
		if (!document) {
			throw InvalidInputException("quackapi_openapi_macros needs an OpenAPI document as JSON; this text is not "
			                            "JSON. Convert a YAML document first");
		}
		root = yyjson_doc_get_root(document.get());
		const auto version = QuackapiJsonString(yyjson_obj_get(root, "openapi"));
		if (!StringUtil::StartsWith(version, "3.")) {
			throw InvalidInputException("quackapi_openapi_macros needs an OpenAPI 3.0 or 3.1 document%s",
			                            yyjson_obj_get(root, "swagger") ? ". This is Swagger 2.0; convert it first"
			                                                            : "");
		}
		if (schema.empty()) {
			throw InvalidInputException("quackapi_openapi_macros needs the name of a schema for the macros");
		}
		// "temp"."getenv" and "main"."getenv" are found where nothing but getenv is written. A name that is a
		// database's means its schema main.
		bool searched = DatabaseManager::Get(context).GetDatabase(context, Identifier(schema)) != nullptr;
		for (auto &entry : ClientData::Get(context).catalog_search_path->Get()) {
			searched = searched || entry.GetSchema() == schema;
		}
		if (searched) {
			throw InvalidInputException(
			    "quackapi_openapi_macros needs a schema of its own for the macros, such as 'shop'. In \"%s\" an "
			    "operation "
			    "with the name of another function, such as getenv, would be called in its place",
			    schema);
		}
		if (!base_url_p.IsNull()) {
			base_url = base_url_p.ToString();
			if (!IsAddress(base_url)) {
				throw InvalidInputException("base_url must start with http:// or https://");
			}
		}
		if (!auth_p.IsNull()) {
			auto expressions = Parser::GetBuiltinParser().ParseExpressionList(auth_p.ToString());
			if (expressions.size() != 1) {
				throw InvalidInputException("auth must be one SQL expression, such as getenv('TOKEN')");
			}
			auth = expressions[0]->ToString();
		}
	}

	vector<Operation> Run() {
		vector<Operation> operations;
		size_t index, count;
		yyjson_val *key, *item;
		yyjson_obj_foreach(ObjectOrEmpty(yyjson_obj_get(root, "paths")), index, count, key, item) {
			for (auto method : {"get", "put", "post", "delete", "options", "head", "patch"}) {
				context.BlockingInterruptCheck();
				auto path_item = Resolve(item);
				auto operation = yyjson_obj_get(path_item, method);
				if (yyjson_is_obj(operation)) {
					operations.push_back(Generate(QuackapiJsonString(key), method, path_item, operation));
				}
			}
		}
		return operations;
	}

private:
	static bool IsAddress(const string &url) {
		const auto lower = StringUtil::Lower(url);
		return StringUtil::StartsWith(lower, "http://") || StringUtil::StartsWith(lower, "https://");
	}

	//! Follows "$ref" to another place in the document. Null when it leads nowhere.
	yyjson_val *Resolve(yyjson_val *value) const {
		for (int i = 0; i < MAX_REFERENCES; i++) {
			auto reference = yyjson_obj_get(value, "$ref");
			if (!yyjson_is_str(reference)) {
				return value;
			}
			const auto target = QuackapiJsonString(reference);
			if (target.empty() || target[0] != '#') {
				return nullptr;
			}
			auto pointer = StringUtil::URLDecode(target.substr(1));
			value = yyjson_doc_ptr_getn(document.get(), pointer.c_str(), pointer.size());
		}
		return nullptr;
	}

	static bool IsTrue(yyjson_val *object, const char *member) {
		return yyjson_is_true(yyjson_obj_get(object, member));
	}

	//! OpenAPI 3.1 allows several types: ["array", "null"].
	static bool HasType(yyjson_val *value, const char *name) {
		auto type = yyjson_obj_get(value, "type");
		size_t index, count;
		yyjson_val *member;
		yyjson_arr_foreach(type, index, count, member) {
			if (yyjson_equals_str(member, name)) {
				return true;
			}
		}
		return yyjson_equals_str(type, name);
	}

	//! False when one operation has led to too many schemas.
	bool MayLook() {
		if (++schemas % 1000 == 0) {
			context.BlockingInterruptCheck();
		}
		return schemas <= MAX_SCHEMAS;
	}

	//! What a value can be, looking into anyOf, oneOf and allOf: objects, other things, or both.
	struct Kinds {
		bool object = false;
		bool other = false;
	};
	Kinds KindsOf(yyjson_val *described, int depth = 0) {
		Kinds kinds;
		described = Resolve(described);
		if (depth > MAX_REFERENCES || !MayLook()) {
			return kinds;
		}
		bool combined = false;
		for (auto word : {"anyOf", "oneOf", "allOf"}) {
			size_t index, count;
			yyjson_val *choice;
			yyjson_arr_foreach(yyjson_obj_get(described, word), index, count, choice) {
				const auto inner = KindsOf(choice, depth + 1);
				kinds.object = kinds.object || inner.object;
				kinds.other = kinds.other || inner.other;
				combined = true;
			}
		}
		if (HasType(described, "array")) {
			const auto items = KindsOf(yyjson_obj_get(described, "items"), depth + 1);
			kinds.object = kinds.object || (items.object && !items.other);
			kinds.other = kinds.other || !items.object || items.other;
		} else if (HasType(described, "object") || yyjson_obj_get(described, "properties")) {
			kinds.object = true;
		} else if (!combined && !HasType(described, "null") && !IsEmptyText(described)) {
			kinds.other = true;
		}
		return kinds;
	}

	//! {"enum": [""]}: nothing but the empty text, which some services take to clear an object.
	static bool IsEmptyText(yyjson_val *described) {
		auto values = yyjson_obj_get(described, "enum");
		return yyjson_arr_size(values) == 1 && yyjson_equals_str(yyjson_arr_get_first(values), "");
	}

	//! A form or a query has no agreed way to write these.
	bool OnlyObjects(yyjson_val *described) {
		const auto kinds = KindsOf(described);
		return kinds.object && !kinds.other;
	}

	string ServerOf(yyjson_val *path_item, yyjson_val *operation) const {
		if (!base_url.empty()) {
			return base_url;
		}
		for (auto holder : {operation, path_item, root}) {
			auto server = yyjson_arr_get_first(yyjson_obj_get(holder, "servers"));
			auto variables = yyjson_obj_get(server, "variables");
			string url;
			// Once, and not in what a variable stands for: variables that name each other could fill the memory.
			SplitPath(
			    QuackapiJsonString(yyjson_obj_get(server, "url")), [&](const string &text) { url += text; },
			    [&](const string &name) {
				    auto variable = yyjson_obj_getn(variables, name.data(), name.size());
				    url += variable ? QuackapiJsonString(yyjson_obj_get(variable, "default")) : "{" + name + "}";
				    if (url.size() > MAX_ADDRESS) {
					    throw InvalidInputException("The address of a server in the document is too long");
				    }
			    });
			if (IsAddress(url)) {
				return url;
			}
		}
		throw InvalidInputException("The document names no server with a full address. Pass base_url := 'https://…'");
	}

	void CountBytes(const string &text) {
		written_bytes += text.size();
		if (written_bytes > MAX_WRITTEN_BYTES) {
			throw InvalidInputException("The document describes too much: its macros need more than 64 MB");
		}
	}

	Operation Generate(const string &path, const string &method, yyjson_val *path_item, yyjson_val *operation) {
		Operation result;
		const auto id = QuackapiJsonString(yyjson_obj_get(operation, "operationId"));
		result.name = TakeName(names, SafeName(id.empty() ? method + "_" + path : id));
		result.method = StringUtil::Upper(method);
		result.path = path;
		result.summary = QuackapiJsonString(yyjson_obj_get(operation, "summary"));
		CountBytes(result.summary);
		const auto server = ServerOf(path_item, operation);
		left_out.clear();
		schemas = 0;
		try {
			auto statement = Statement(result, server, path_item, operation);
			CountBytes(statement);
			result.statement = Value(std::move(statement));
		} catch (const CannotCall &problem) {
			result.note = Value("no macro: " + problem.reason);
			return result;
		}
		if (!left_out.empty()) {
			const auto note = "left out: " + StringUtil::Join(left_out, ", ");
			CountBytes(note);
			result.note = Value(note);
		}
		return result;
	}

	string Statement(const Operation &target, const string &server, yyjson_val *path_item, yyjson_val *operation) {
		if (target.path.empty() || target.path[0] != '/') {
			throw CannotCall {"its path does not start with /"};
		}
		vector<Argument> arguments;
		if (target.path.size() > MAX_ADDRESS) {
			throw CannotCall {"its path is too long"};
		}
		taken_names_t taken = {{"auth", 1}, {"base_url", 1}, {"timeout_ms", 1}, {"retries", 1}};
		ReadParameters(target.path, path_item, operation, taken, arguments);
		auto body = ReadBody(operation, taken, arguments);

		vector<string> query, headers;
		auto authorization = Authorization(operation, query, headers);
		for (auto &argument : arguments) {
			if (argument.place == Place::QUERY) {
				query.push_back(Pair(argument));
			} else if (argument.place == Place::HEADER) {
				headers.push_back(Literal(argument.wire_name) + ": " + Text(argument, false));
			}
		}

		string declared;
		for (auto required : {true, false}) {
			for (auto &argument : arguments) {
				if (argument.required == required) {
					declared += argument.column + (required ? ", " : " := NULL, ");
				}
			}
		}
		if (authorization) {
			declared += "\"auth\" := NULL, ";
		}
		declared += "\"base_url\" := " + Literal(server) + ", \"timeout_ms\" := NULL, \"retries\" := NULL";

		auto call = "quackapi_fetch(" + Literal(target.method) + ", rtrim(\"base_url\", '/') || " +
		            PathExpression(target.path, arguments);
		if (!query.empty()) {
			call += " || coalesce('?' || nullif(concat_ws('&', " + StringUtil::Join(query, ", ") + "), ''), '')";
		}
		call += body;
		if (!headers.empty()) {
			call += ", headers := MAP {" + StringUtil::Join(headers, ", ") + "}";
		}
		return "CREATE OR REPLACE MACRO " + QuackapiQuoteIdentifier(schema) + "." +
		       QuackapiQuoteIdentifier(target.name) + "(" + declared + ") AS " + call +
		       ", timeout_ms := \"timeout_ms\", retries := \"retries\")";
	}

	void AddArgument(vector<Argument> &arguments, taken_names_t &taken, Argument argument) {
		argument.column = QuackapiQuoteIdentifier(TakeName(taken, SafeName(argument.wire_name)));
		arguments.push_back(std::move(argument));
	}

	void ReadParameters(const string &path, yyjson_val *path_item, yyjson_val *operation, taken_names_t &taken,
	                    vector<Argument> &arguments) {
		// The names in the path first, in the order in which one reads them.
		std::set<string> in_path;
		for (auto &name : PathNames(path)) {
			if (in_path.insert(name).second) {
				Argument argument;
				argument.wire_name = name;
				argument.place = Place::PATH;
				argument.required = true;
				AddArgument(arguments, taken, std::move(argument));
			}
		}
		// A parameter of the operation replaces the same one of the path.
		std::set<string> seen;
		for (auto holder : {operation, path_item}) {
			size_t index, count;
			yyjson_val *entry;
			yyjson_arr_foreach(yyjson_obj_get(holder, "parameters"), index, count, entry) {
				auto parameter = Resolve(entry);
				const auto place = QuackapiJsonString(yyjson_obj_get(parameter, "in"));
				const auto name = QuackapiJsonString(yyjson_obj_get(parameter, "name"));
				const auto key = place + " " + (place == "header" ? StringUtil::Lower(name) : name);
				if (!parameter) {
					left_out.push_back("a parameter that is described elsewhere");
				} else if (seen.insert(key).second) {
					ReadParameter(place, name, parameter, taken, arguments);
				}
			}
		}
	}

	void ReadParameter(const string &place, const string &name, yyjson_val *parameter, taken_names_t &taken,
	                   vector<Argument> &arguments) {
		auto described = Resolve(yyjson_obj_get(parameter, "schema"));
		const auto style = QuackapiJsonString(yyjson_obj_get(parameter, "style"));
		Argument argument;
		argument.wire_name = name;
		argument.required = IsTrue(parameter, "required");
		argument.json = yyjson_obj_get(parameter, "content") != nullptr;
		argument.list = HasType(described, "array");
		if (place == "path") {
			for (auto &known : arguments) {
				if (known.place == Place::PATH && known.wire_name == name) {
					known.list = argument.list;
					known.separator = ",";
				}
			}
			return;
		}
		if (place == "header") {
			for (auto ignored : {"accept", "content-type", "authorization"}) {
				if (StringUtil::CIEquals(name, ignored)) {
					return; // as OpenAPI says
				}
			}
			argument.place = Place::HEADER;
			argument.separator = ",";
		} else if (place == "query" &&
		           (argument.json || !(OnlyObjects(described) || (argument.list && style == "deepObject")))) {
			argument.place = Place::QUERY;
			const bool repeats =
			    (style.empty() || style == "form") && !yyjson_is_false(yyjson_obj_get(parameter, "explode"));
			argument.separator = repeats                     ? ""
			                     : style == "spaceDelimited" ? "%20"
			                     : style == "pipeDelimited"  ? "%7C"
			                                                 : ",";
		} else {
			if (argument.required) {
				throw CannotCall {"the " + place + " parameter " + name + " cannot be sent"};
			}
			left_out.push_back("the " + place + " parameter " + name);
			return;
		}
		AddArgument(arguments, taken, std::move(argument));
	}

	//! Adds the arguments of the body. Returns the arguments of quackapi_fetch that send it, or "".
	string ReadBody(yyjson_val *operation, taken_names_t &taken, vector<Argument> &arguments) {
		auto declared = yyjson_obj_get(operation, "requestBody");
		auto request_body = Resolve(declared);
		if (declared && !request_body) {
			throw CannotCall {"its body is described elsewhere"};
		}
		if (!request_body) {
			return string();
		}
		const bool required = IsTrue(request_body, "required");
		string type;
		yyjson_val *described = nullptr;
		size_t index, count;
		yyjson_val *key, *media;
		yyjson_obj_foreach(ObjectOrEmpty(yyjson_obj_get(request_body, "content")), index, count, key, media) {
			const auto name = QuackapiJsonString(key);
			if (type.empty() || (!IsJson(type) && (IsJson(name) || (!IsForm(type) && IsForm(name))))) {
				type = name;
				described = Resolve(yyjson_obj_get(media, "schema"));
			}
		}
		if (StringUtil::StartsWith(StringUtil::Lower(type), "multipart/")) {
			throw CannotCall {"it takes " + type};
		}
		if (!required && yyjson_is_false(yyjson_obj_get(described, "additionalProperties")) &&
		    yyjson_obj_size(yyjson_obj_get(described, "properties")) == 0) {
			return string();
		}
		if (type.empty() || type.find('*') != string::npos) {
			type = "application/octet-stream";
		}
		const auto content_type = ", content_type := " + Literal(type);

		vector<Argument> fields;
		unordered_map<string, idx_t> known;
		if ((IsJson(type) || IsForm(type)) && ReadFields(described, 0, fields, known) && !fields.empty()) {
			vector<string> parts;
			for (auto &field : fields) {
				if (IsForm(type) && field.json) {
					if (field.required) {
						throw CannotCall {"the body field " + field.wire_name + " cannot be sent in a form"};
					}
					left_out.push_back("the body field " + field.wire_name);
					continue;
				}
				field.required = field.required && required;
				AddArgument(arguments, taken, field);
				if (IsForm(type)) {
					parts.push_back(Pair(arguments.back()));
				} else {
					parts.push_back(Literal(JsonText(field.wire_name) + ":") + " || nullif(to_json(" +
					                arguments.back().column + ")::VARCHAR, 'null')");
				}
			}
			auto joined = "concat_ws(" + string(IsForm(type) ? "'&'" : "','");
			for (auto &part : parts) {
				joined += ", " + part;
			}
			joined += ")";
			if (!required) {
				joined = "nullif(" + joined + ", '')";
			}
			return ", body := " + (IsForm(type) ? joined : "'{' || " + joined + " || '}'") + content_type;
		}
		Argument whole;
		whole.wire_name = "body";
		whole.place = Place::BODY;
		whole.required = required;
		AddArgument(arguments, taken, std::move(whole));
		auto &column = arguments.back().column;
		return ", body := " + (IsJson(type) ? "to_json(" + column + ")::VARCHAR" : column) + content_type;
	}

	static bool IsJson(const string &type) {
		const auto name = StringUtil::Lower(type.substr(0, type.find(';')));
		return name == "application/json" || StringUtil::EndsWith(name, "+json");
	}
	static bool IsForm(const string &type) {
		return StringUtil::Lower(type.substr(0, type.find(';'))) == "application/x-www-form-urlencoded";
	}
	static string JsonText(const string &text) {
		std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
		                                                                    yyjson_mut_doc_free);
		std::unique_ptr<char, decltype(&free)> written(
		    yyjson_mut_val_write(yyjson_mut_strn(doc.get(), text.data(), text.size()), 0, nullptr), free);
		return written ? string(written.get()) : string("\"\"");
	}

	//! The properties of an object. False when the schema says more than that, so the body has to come as a whole.
	//! `known` has the place of each name in `fields`.
	bool ReadFields(yyjson_val *described, int depth, vector<Argument> &fields, unordered_map<string, idx_t> &known) {
		described = Resolve(described);
		if (!described || depth > MAX_REFERENCES || !MayLook() || yyjson_obj_get(described, "oneOf") ||
		    yyjson_obj_get(described, "anyOf")) {
			return false;
		}
		size_t index, count;
		yyjson_val *key, *property;
		yyjson_arr_foreach(yyjson_obj_get(described, "allOf"), index, count, property) {
			if (!ReadFields(property, depth + 1, fields, known)) {
				return false;
			}
		}
		yyjson_obj_foreach(ObjectOrEmpty(yyjson_obj_get(described, "properties")), index, count, key, property) {
			property = Resolve(property);
			const auto name = QuackapiJsonString(key);
			if (!MayLook()) {
				return false;
			}
			if (IsTrue(property, "readOnly") || !known.emplace(name, fields.size()).second) {
				continue;
			}
			Argument field;
			field.wire_name = name;
			field.place = Place::BODY;
			field.list = HasType(property, "array");
			field.json = OnlyObjects(property);
			fields.push_back(std::move(field));
		}
		yyjson_arr_foreach(yyjson_obj_get(described, "required"), index, count, property) {
			auto field = known.find(QuackapiJsonString(property));
			if (field != known.end()) {
				fields[field->second].required = true;
			}
		}
		return true;
	}

	//! Adds the header or query value that signs the call in. False when the operation needs none.
	bool Authorization(yyjson_val *operation, vector<string> &query, vector<string> &headers) {
		auto security = yyjson_obj_get(operation, "security");
		if (!security) {
			security = yyjson_obj_get(root, "security");
		}
		const auto value =
		    auth.empty() ? string("\"auth\"::VARCHAR") : "coalesce(\"auth\"::VARCHAR, (" + auth + ")::VARCHAR)";
		if (!security) {
			// Many documents forget to say how one signs in.
			headers.push_back("'Authorization': 'Bearer ' || " + value);
			return true;
		}
		auto schemes = yyjson_obj_get(Resolve(yyjson_obj_get(root, "components")), "securitySchemes");
		size_t index, count;
		yyjson_val *choice;
		yyjson_arr_foreach(security, index, count, choice) {
			size_t member_index, member_count;
			yyjson_val *key, *scopes;
			yyjson_obj_foreach(ObjectOrEmpty(choice), member_index, member_count, key, scopes) {
				auto scheme = Resolve(yyjson_obj_get(schemes, yyjson_get_str(key)));
				const auto type = QuackapiJsonString(yyjson_obj_get(scheme, "type"));
				const auto name = QuackapiJsonString(yyjson_obj_get(scheme, "name"));
				const auto place = QuackapiJsonString(yyjson_obj_get(scheme, "in"));
				const auto http_scheme = StringUtil::Lower(QuackapiJsonString(yyjson_obj_get(scheme, "scheme")));
				if (type == "apiKey" && place == "header") {
					headers.push_back(Literal(name) + ": " + value);
				} else if (type == "apiKey" && place == "query") {
					query.push_back(Literal(Encoded(name) + "=") + " || url_encode(" + value + ")");
				} else if (type == "apiKey" && place == "cookie") {
					headers.push_back("'Cookie': " + Literal(name + "=") + " || " + value);
				} else if (type == "http" && http_scheme == "basic") {
					headers.push_back("'Authorization': 'Basic ' || to_base64(encode(" + value + "))");
				} else if ((type == "http" && http_scheme == "bearer") || type == "oauth2" || type == "openIdConnect") {
					headers.push_back("'Authorization': 'Bearer ' || " + value);
				} else {
					continue;
				}
				return true;
			}
		}
		return false;
	}

	static string Encoded(const string &text) {
		return StringUtil::URLEncode(text);
	}

	//! The value as text for a header, or percent-encoded.
	static string Text(const Argument &argument, bool encoded) {
		if (argument.json) {
			const auto json = "to_json(" + argument.column + ")::VARCHAR";
			return encoded ? "url_encode(" + json + ")" : json;
		}
		if (argument.list) {
			const auto element = encoded ? "url_encode(value_)" : "value_";
			return "array_to_string(list_transform(" + argument.column + "::VARCHAR[], lambda value_: " + element +
			       "), " + QuackapiQuoteLiteral(argument.separator) + ")";
		}
		const auto text = argument.column + "::VARCHAR";
		return encoded ? "url_encode(" + text + ")" : text;
	}

	//! name=value for a query or a form. NULL, which leaves it out, when the argument is.
	static string Pair(const Argument &argument) {
		const auto name = Literal(Encoded(argument.wire_name) + "=");
		if (argument.list && !argument.json && argument.separator.empty()) {
			return "array_to_string(list_transform(" + argument.column + "::VARCHAR[], lambda value_: " + name +
			       " || url_encode(value_)), '&')";
		}
		return name + " || " + Text(argument, true);
	}

	//! Calls `text` and `name` for the parts of /a/{b}/c.
	static void SplitPath(const string &path, const std::function<void(const string &)> &text,
	                      const std::function<void(const string &)> &name) {
		size_t at = 0;
		while (at < path.size()) {
			const auto open = path.find('{', at);
			const auto close = open == string::npos ? open : path.find('}', open);
			if (close == string::npos) {
				text(path.substr(at));
				return;
			}
			if (open > at) {
				text(path.substr(at, open - at));
			}
			name(path.substr(open + 1, close - open - 1));
			at = close + 1;
		}
	}

	static vector<string> PathNames(const string &path) {
		vector<string> result;
		SplitPath(
		    path, [](const string &) {}, [&](const string &name) { result.push_back(name); });
		return result;
	}

	static string PathExpression(const string &path, const vector<Argument> &arguments) {
		vector<string> parts;
		SplitPath(
		    path,
		    [&](const string &text) {
			    string escaped;
			    for (auto c : text) {
				    const bool allowed = StringUtil::CharacterIsAlphaNumeric(c) ||
				                         (c != '\0' && string("-._~!$&'()*+,;=:@/%").find(c) != string::npos);
				    escaped += allowed ? string(1, c) : Encoded(string(1, c));
			    }
			    parts.push_back(Literal(escaped));
		    },
		    [&](const string &name) {
			    for (auto &argument : arguments) {
				    if (argument.place == Place::PATH && argument.wire_name == name) {
					    // An empty segment or a dot segment would call another operation.
					    parts.push_back("list_transform([" + Text(argument, true) +
					                    "], lambda value_: CASE WHEN value_ IN ('', '.', '..') THEN error(" +
					                    Literal(SafeName(name) + " must not be empty, . or ..") +
					                    ") ELSE value_ END)[1]");
					    return;
				    }
			    }
		    });
		return StringUtil::Join(parts, " || ");
	}

	QuackapiJsonDocument document;
	yyjson_val *root;
	const string schema;
	string base_url;
	string auth;
	taken_names_t names;
	idx_t written_bytes = 0;
	ClientContext &context;
	vector<string> left_out;
	idx_t schemas = 0;
};

struct MacrosBindData : public TableFunctionData {};

struct MacrosState : public LocalTableFunctionState {
	idx_t row = 0;
	bool read = false;
	vector<Operation> operations;
	idx_t next = 0;
};

unique_ptr<FunctionData> MacrosBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	for (auto name : {"name", "method", "path", "summary", "note", "statement"}) {
		names.emplace_back(name);
		types.push_back(LogicalType::VARCHAR);
	}
	return make_uniq<MacrosBindData>();
}

unique_ptr<LocalTableFunctionState> MacrosInit(ExecutionContext &, TableFunctionInitInput &,
                                               GlobalTableFunctionState *) {
	return make_uniq<MacrosState>();
}

OperatorResultType MacrosPerRow(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                DataChunk &output) {
	auto &state = data.local_state->Cast<MacrosState>();
	while (state.row < input.size()) {
		if (!state.read) {
			auto argument = [&](idx_t column) {
				return column < input.ColumnCount() ? input.data[column].GetValue(state.row) : Value();
			};
			state.operations.clear();
			if (!argument(0).IsNull() && !argument(1).IsNull()) {
				state.operations =
				    Generator(context.client, argument(0).ToString(), argument(1).ToString(), argument(2), argument(3))
				        .Run();
			}
			state.next = 0;
			state.read = true;
		}
		idx_t rows = 0;
		for (; rows < STANDARD_VECTOR_SIZE && state.next < state.operations.size(); rows++, state.next++) {
			auto &operation = state.operations[state.next];
			idx_t column = 0;
			for (auto &value : {Value(operation.name), Value(operation.method), Value(operation.path),
			                    operation.summary.empty() ? Value(LogicalType::VARCHAR) : Value(operation.summary),
			                    operation.note, operation.statement}) {
				output.data[column++].SetValue(rows, value);
			}
		}
		if (rows > 0) {
			output.SetChildCardinality(rows);
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
		state.read = false;
		state.row++;
	}
	state.row = 0;
	return OperatorResultType::NEED_MORE_INPUT;
}

} // namespace

void RegisterQuackapiOpenApiClient(ExtensionLoader &loader) {
	TableFunction function("quackapi_openapi_macros", {}, nullptr, MacrosBind, nullptr, MacrosInit);
	function.in_out_function = MacrosPerRow;
	function.GetSignature()
	    .AddParameter("document", LogicalType::VARCHAR)
	    .AddParameter("schema_name", LogicalType::VARCHAR)
	    .AddParameter("base_url", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
	    .AddParameter("auth", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	QuackapiRegister(loader, function);
}

} // namespace duckdb
