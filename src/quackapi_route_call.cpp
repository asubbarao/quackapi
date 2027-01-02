#include "quackapi_body_format.hpp"
#include "quackapi_route_call.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"

#include <algorithm>

#include "quackapi_graphql.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_openapi.hpp"
#include "quackapi_param.hpp"
#include "quackapi_server.hpp"
#include "quackapi_util.hpp"

#include "httplib.hpp"
#include "quackapi_yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

namespace {

//! Numbers stay as the text the client sent, so a DECIMAL or a 64-bit ID reaches the route unchanged.
string Quote(const string &text) {
	return "\"" + QuackapiJsonEscape(text) + "\"";
}

//! A JSON value as a path or query string carries it: strings bare, everything else as JSON text.
string WireText(yyjson_val *value) {
	return yyjson_is_str(value) ? QuackapiJsonString(value) : QuackapiWriteJson(value);
}

const QuackapiParamSpec *FindSpec(const QuackapiRoute &route, const string &wire_name) {
	for (auto &spec : route.params) {
		// Not compared with QUERY, which is a macro in the system's resolver headers.
		if (spec.source != QuackapiParamSource::HEADER && spec.source != QuackapiParamSource::COOKIE &&
		    StringUtil::CIEquals(spec.external_name.empty() ? spec.name : spec.external_name, wire_name)) {
			return &spec;
		}
	}
	return nullptr;
}

//! Turn the arguments into the route's own request. Returns false with a message.
bool BuildRequest(const QuackapiRouteCall &tool, yyjson_val *arguments, quackapi_httplib::Request &call,
                  string &error) {
	case_insensitive_map_t<string> path_values;
	string body_fields;
	size_t index, count;
	yyjson_val *key, *value;
	if (arguments) {
		yyjson_obj_foreach(arguments, index, count, key, value) {
			const auto name = QuackapiJsonString(key);
			auto argument = tool.Find(name);
			if (!argument) {
				error = "Unknown argument \"" + name + "\". This tool takes: " + tool.ArgumentNames();
				return false;
			}
			switch (argument->place) {
			case QuackapiArgumentPlace::PATH: {
				const auto text = yyjson_is_ctn(value) || yyjson_is_null(value) ? string() : WireText(value);
				path_values[argument->wire_name] = text;
				break;
			}
			case QuackapiArgumentPlace::QUERY_STRING:
				// A query string has no null; leaving the parameter out means the same.
				if (yyjson_is_arr(value) && argument->IsList()) {
					// A query string repeats the name for each value of a list.
					size_t item_index, item_count;
					yyjson_val *item;
					yyjson_arr_foreach(value, item_index, item_count, item) {
						call.params.emplace(argument->wire_name, WireText(item));
					}
				} else if (!yyjson_is_null(value)) {
					call.params.emplace(argument->wire_name, WireText(value));
				}
				break;
			case QuackapiArgumentPlace::BODY_FIELD:
				body_fields +=
				    (body_fields.empty() ? "" : ",") + Quote(argument->wire_name) + ":" + QuackapiWriteJson(value);
				break;
			case QuackapiArgumentPlace::WHOLE_BODY:
				call.body = QuackapiWriteJson(value);
				break;
			}
		}
	}
	if (QuackapiMethodHasBody(tool.route.method) || !call.body.empty()) {
		if (call.body.empty()) {
			call.body = "{" + body_fields + "}";
		}
		call.set_header("Content-Type", "application/json");
		call.set_header("Content-Length", std::to_string(call.body.size()));
	}
	call.method = tool.route.method;
	call.path.clear();
	call.target.clear();
	auto segments = StringUtil::Split(tool.route.pattern, '/');
	for (auto &segment : segments) {
		if (segment.empty()) {
			continue;
		}
		string text = segment, name;
		bool rest_of_path = false;
		if (QuackapiPathCapture(segment, name, rest_of_path)) {
			auto entry = path_values.find(name);
			if (entry == path_values.end()) {
				error = "Missing required argument \"" + name + "\"";
				return false;
			}
			text = entry->second;
			// One path segment: a slash would address some other route.
			if (text.empty() || (!rest_of_path && text.find('/') != string::npos)) {
				error = "Argument \"" + name + "\" must be a non-empty value" + (rest_of_path ? "" : " without \"/\"");
				return false;
			}
		}
		call.path += "/" + text;
		call.target += "/" + StringUtil::Replace(quackapi_httplib::encode_uri_component(text), "%2F", "/");
	}
	if (call.path.empty() || (tool.route.pattern.size() > 1 && tool.route.pattern.back() == '/')) {
		call.path += "/";
		call.target += "/";
	}
	if (!call.params.empty()) {
		call.target = quackapi_httplib::append_query_params(call.target, call.params);
	}
	return true;
}

//! Built-in paths are answered before any route is matched, so a captured value must not spell one.
bool IsBuiltInPath(DatabaseInstance &db, const string &path) {
	for (auto &built_in : {"/health", "/healthz", "/openapi.json", "/docs", "/redoc"}) {
		if (path == built_in) {
			return true;
		}
	}
	QuackapiGraphqlRoute graphql;
	GraphqlResource resource;
	return GraphqlFindEndpoint(db, path, graphql, resource);
}

//! The schema of a parameter with its description and example, which OpenAPI keeps next to the schema.
string SchemaWithNotes(yyjson_val *schema, yyjson_val *parameter) {
	string notes;
	auto description = yyjson_obj_get(parameter, "description");
	if (description && !yyjson_obj_get(schema, "description")) {
		notes += ",\"description\":" + QuackapiWriteJson(description);
	}
	auto example = yyjson_obj_get(parameter, "example");
	if (example && !yyjson_obj_get(schema, "example")) {
		notes += ",\"examples\":[" + QuackapiWriteJson(example) + "]";
	}
	auto json = QuackapiWriteJson(schema);
	if (!notes.empty()) {
		json.insert(json.size() - 1, json.size() > 2 ? notes : notes.substr(1));
	}
	return json;
}

} // namespace

bool QuackapiRouteArgument::IsList() const {
	return StringUtil::StartsWith(schema, "{\"type\":\"array\"") ||
	       StringUtil::StartsWith(schema, "{\"type\":[\"array\"");
}

string QuackapiRouteCall::ArgumentNames() const {
	vector<string> names;
	for (auto &argument : arguments) {
		names.push_back(argument.name);
	}
	return names.empty() ? "none" : StringUtil::Join(names, ", ");
}

const QuackapiRouteArgument *QuackapiRouteCall::Find(const string &name) const {
	for (auto &argument : arguments) {
		if (StringUtil::CIEquals(argument.name, name)) {
			return &argument;
		}
	}
	return nullptr;
}

QuackapiRouteCall QuackapiDescribeRoute(DatabaseInstance &db, const QuackapiRoute &route) {
	QuackapiRouteCall call;
	call.route = route;
	auto document = QuackapiReadJson(BuildOpenApiDocument(db, vector<QuackapiRoute> {route}, QuackapiApiInfo(), true));
	auto paths = yyjson_obj_get(yyjson_doc_get_root(document.get()), "paths");
	auto path_item = yyjson_obj_iter_get_val(yyjson_obj_iter_with(paths).cur);
	auto operation = yyjson_obj_get(path_item, StringUtil::Lower(route.method).c_str());
	if (!operation) {
		throw InvalidInputException("Route \"%s\" has no OpenAPI operation", route.name);
	}
	auto body_schema = yyjson_obj_get(
	    yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(operation, "requestBody"), "content"), "application/json"),
	    "schema");
	auto body_properties = yyjson_obj_get(body_schema, "properties");
	auto parameters = yyjson_obj_get(operation, "parameters");

	size_t index, count;
	yyjson_val *parameter;
	const bool declared_body = !route.body_schema.empty() || !route.body_type.empty();
	// A handler that reads $body has a body without described fields.
	const bool whole_body = declared_body || (body_schema && !body_properties);
	yyjson_arr_foreach(parameters, index, count, parameter) {
		const auto in = QuackapiJsonString(yyjson_obj_get(parameter, "in"));
		const auto wire_name = QuackapiJsonString(yyjson_obj_get(parameter, "name"));
		auto schema = yyjson_obj_get(parameter, "schema");
		if (in == "path") {
			call.arguments.push_back(
			    {wire_name, wire_name, QuackapiArgumentPlace::PATH, true, SchemaWithNotes(schema, parameter)});
			continue;
		}
		if (in != "query") {
			continue;
		}
		auto spec = FindSpec(route, wire_name);
		auto in_body = yyjson_obj_getn(body_properties, wire_name.data(), wire_name.size());
		if (declared_body && in_body) {
			continue; // a member of the body argument
		}
		const bool renamed = spec && !spec->external_name.empty();
		const bool body_field = QuackapiMethodHasBody(route.method) && !whole_body && !renamed;
		call.arguments.push_back({renamed ? spec->name : wire_name, wire_name,
		                          body_field ? QuackapiArgumentPlace::BODY_FIELD : QuackapiArgumentPlace::QUERY_STRING,
		                          !(spec && spec->has_default),
		                          SchemaWithNotes(body_field && in_body ? in_body : schema, parameter)});
	}
	if (!whole_body && body_properties) {
		auto required = yyjson_obj_get(body_schema, "required");
		yyjson_val *key, *schema;
		yyjson_obj_foreach(body_properties, index, count, key, schema) {
			const auto name = QuackapiJsonString(key);
			if (call.Find(name)) {
				continue; // also a parameter
			}
			bool is_required = false;
			size_t required_index, required_count;
			yyjson_val *required_name;
			yyjson_arr_foreach(required, required_index, required_count, required_name) {
				is_required = is_required || QuackapiJsonString(required_name) == name;
			}
			call.arguments.push_back(
			    {name, name, QuackapiArgumentPlace::BODY_FIELD, is_required, QuackapiWriteJson(schema)});
		}
	}
	if (whole_body) {
		string schema =
		    declared_body ? QuackapiWriteJson(body_schema) : string("{\"description\":\"The JSON request body\"}");
		// The body is one property of the arguments, so its local references start one level down.
		schema = StringUtil::Replace(schema, "\"$ref\":\"#/", "\"$ref\":\"#/properties/body/");
		schema = StringUtil::Replace(schema, "\"$ref\":\"#\"", "\"$ref\":\"#/properties/body\"");
		call.arguments.push_back({"body", "body", QuackapiArgumentPlace::WHOLE_BODY, true, std::move(schema)});
	}
	auto answers = yyjson_obj_get(operation, "responses");
	auto answer = yyjson_obj_get(yyjson_obj_get(answers, std::to_string(route.status).c_str()), "content");
	call.answer_schema =
	    QuackapiWriteJson(yyjson_obj_get(yyjson_obj_iter_get_val(yyjson_obj_iter_with(answer).cur), "schema"));
	return call;
}

string QuackapiRouteCallError(const QuackapiRoute &route, const string &answer) {
	if (route.method == "HEAD") {
		return "a HEAD route has no answer to return";
	}
	for (auto &param : route.params) {
		if (QuackapiIsUpload(param)) {
			return string("PARAM ") + (QuackapiIsFile(param) ? "FILE" : "UPLOAD") +
			       " takes a file, and arguments are JSON";
		}
	}
	if (route.body_blob) {
		return "BODY BLOB takes raw bytes, and arguments are JSON";
	}
	if (route.body_rows) {
		return QuackapiBodyClause(route) + (QuackapiBodyNeedsFile(route) ? " takes rows" : " takes Arrow data") +
		       ", and arguments are JSON";
	}
	if (route.response_format == "parquet" || route.response_format == "arrow" || route.response_format == "binary") {
		return "FORMAT " + route.response_format + " answers with bytes, and " + answer + " is text";
	}
	if (!route.async_queue.empty()) {
		return "ASYNC answers with a job to ask about later, and " + answer + " is the result itself";
	}
	if (route.idempotency_required) {
		return "IDEMPOTENT (required = true) needs a header of its own for every call, and arguments are JSON";
	}
	if (route.stream) {
		return string(route.response_format == "sse" ? "FORMAT sse" : "WITH (stream := true)") +
		       " sends rows while the query runs, and " + answer + " comes all at once";
	}
	return string();
}

bool QuackapiRouteCaller::Call(const QuackapiRouteCall &route, yyjson_val *arguments,
                               const quackapi_httplib::Request &req, quackapi_httplib::Response &answer,
                               string &error) const {
	// The caller's own request with a different address and body: credentials, client IP and the
	// disconnect check carry over.
	quackapi_httplib::Request call = req;
	call.params.clear();
	call.form = quackapi_httplib::MultipartFormData();
	call.body.clear();
	for (auto &name : {"Content-Type", "Content-Length", "Content-Encoding", "Transfer-Encoding", "Accept",
	                   "Accept-Encoding", "Range", "If-None-Match", "If-Modified-Since"}) {
		call.headers.erase(name);
	}
	call.set_header("Accept", "application/json");
	if (!BuildRequest(route, arguments, call, error)) {
		return false;
	}
	// Another route can match the same path (/orders/latest beside /orders/:id), and it was not offered.
	if (IsBuiltInPath(db, call.path) || !reaches_route(call.method, call.path, route.route.name)) {
		error = "These arguments address a different route: " + call.method + " " + call.target;
		return false;
	}
	// A key in the address of the caller's request signs this one in too.
	QuackapiAuth auth;
	if (!route.route.require_auth.empty() && QuackapiState::Get(db).GetAuth(route.route.require_auth, auth) &&
	    !auth.query_param.empty() && req.has_param(auth.query_param)) {
		call.params.erase(auth.query_param);
		call.params.emplace(auth.query_param, req.get_param_value(auth.query_param));
	}
	handle_request(call, answer);
	return true;
}

//===--------------------------------------------------------------------===//
// quackapi_run_route(name [, params [, claims]])
//===--------------------------------------------------------------------===//

namespace {

//! The limits of the request that this runs in, or else the session's settings.
QuackapiServeOptions RunOptions(ClientContext &context) {
	QuackapiServeOptions options;
	options.access_log = false;
	options.compression = QuackapiCompressionMode::OFF;
	const auto nesting = QuackapiGetNesting(context);
	if (nesting.AtLimit()) {
		throw InvalidInputException("quackapi_run_route nested past quackapi_max_nesting_depth (%lld)",
		                            nesting.max_depth);
	}
	options.nesting = nesting.Inner();
	if (!QuackapiGetServingBudget(context, options.query_timeout_ms, options.max_response_bytes)) {
		auto read = [&](const char *name, int64_t &target) {
			Value setting;
			if (context.TryGetCurrentSetting(name, setting) && !setting.IsNull() && setting.GetValue<int64_t>() > 0) {
				target = setting.GetValue<int64_t>();
			}
		};
		read("quackapi_query_timeout_ms", options.query_timeout_ms);
		read("quackapi_max_response_bytes", options.max_response_bytes);
	}
	return options;
}

//! Claims as a token would give them: text as it is, anything else as JSON.
unordered_map<string, string> ReadClaims(const Value &json) {
	unordered_map<string, string> claims;
	if (json.IsNull()) {
		return claims;
	}
	auto document = QuackapiReadJson(StringValue::Get(json));
	auto root = document ? yyjson_doc_get_root(document.get()) : nullptr;
	if (!yyjson_is_obj(root)) {
		throw InvalidInputException("quackapi_run_route: the claims must be a JSON object");
	}
	size_t index, count;
	yyjson_val *key, *value;
	yyjson_obj_foreach(root, index, count, key, value) {
		if (!yyjson_is_null(value)) {
			claims[QuackapiJsonString(key)] = WireText(value);
		}
	}
	return claims;
}

void RunRouteScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto &db = *context.db;
	auto options = RunOptions(context);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	QuackapiRouteCall route;
	for (idx_t row = 0; row < args.size(); row++) {
		context.InterruptCheck();
		auto name = args.data[0].GetValue(row);
		if (name.IsNull()) {
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		if (!StringUtil::CIEquals(route.route.name, StringValue::Get(name))) {
			const auto routes = QuackapiState::Get(db).LiveRoutes();
			auto found = std::find_if(routes->begin(), routes->end(), [&](const QuackapiRoute &entry) {
				return StringUtil::CIEquals(entry.name, StringValue::Get(name));
			});
			if (found == routes->end()) {
				throw InvalidInputException("Route \"%s\" does not exist", StringValue::Get(name));
			}
			route = QuackapiDescribeRoute(db, *found);
		}
		auto params = args.ColumnCount() > 1 ? args.data[1].GetValue(row) : Value();
		const auto claims = ReadClaims(args.ColumnCount() > 2 ? args.data[2].GetValue(row) : Value());
		options.run_as = &claims;
		result.SetValue(
		    row, Value(QuackapiRunRoute(db, route, params.IsNull() ? string() : StringValue::Get(params), options)));
	}
}

} // namespace

void RegisterQuackapiRunRoute(ExtensionLoader &loader) {
	ScalarFunctionSet functions("quackapi_run_route");
	for (idx_t count = 1; count <= 3; count++) {
		// JSON casts to VARCHAR by itself.
		ScalarFunction function("quackapi_run_route", vector<LogicalType>(count, LogicalType::VARCHAR),
		                        LogicalType::VARCHAR, RunRouteScalar);
		function.SetVolatile();
		// NULL for the parameters means none.
		function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		functions.AddFunction(function);
	}
	RegisterFallible(loader, functions);
}

} // namespace duckdb
