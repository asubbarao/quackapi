#include "quackapi_graphql.hpp"

#include <algorithm>
#include <cstdio>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_result.hpp"
#include "quackapi_yyjson.hpp"

#include "quackapi_error_handler.hpp"
#include "quackapi_graphql_execute.hpp"
#include "quackapi_handler_cache.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

constexpr const char *BUILT_IN = "/graphql";
constexpr const char *RESPONSE_TYPE = "application/graphql-response+json";
//! Longer documents take long to parse and are never written by hand.
constexpr idx_t MAX_DOCUMENT_BYTES = 64 * 1024;
//! Converting JSON recurses.
constexpr idx_t MAX_VARIABLE_NESTING = 100;

struct GraphqlParameters {
	string query;
	string operation_name;
	GraphqlValue variables;
};

[[noreturn]] void BadRequest(const string &message) {
	throw GraphqlException(message, GraphqlLocation(), GRAPHQL_BAD_USER_INPUT);
}

string Text(yyjson_val *value) {
	return string(yyjson_get_str(value), yyjson_get_len(value));
}

GraphqlValue FromJson(yyjson_val *json) {
	GraphqlValue value;
	value.from_json = true;
	size_t index, count;
	yyjson_val *name, *item;
	if (yyjson_is_str(json)) {
		value.kind = GraphqlValueKind::STRING;
		value.text = Text(json);
	} else if (yyjson_is_raw(json)) {
		// The number as written, so that a DECIMAL keeps every digit.
		value.text = string(yyjson_get_raw(json), yyjson_get_len(json));
		value.kind = value.text.find_first_of(".eE") == string::npos ? GraphqlValueKind::INT : GraphqlValueKind::FLOAT;
	} else if (yyjson_is_bool(json)) {
		value.kind = GraphqlValueKind::BOOLEAN;
		value.text = yyjson_is_true(json) ? "true" : "false";
	} else if (yyjson_is_arr(json)) {
		value.kind = GraphqlValueKind::LIST;
		yyjson_arr_foreach(json, index, count, item) {
			value.items.push_back(FromJson(item));
		}
	} else if (yyjson_is_obj(json)) {
		value.kind = GraphqlValueKind::OBJECT;
		yyjson_obj_foreach(json, index, count, name, item) {
			value.fields.emplace_back(Text(name), FromJson(item));
		}
	}
	return value;
}

QuackapiJsonDocument ParseJson(const string &text, const char *what) {
	if (QuackapiJsonNestingExceeds(text, MAX_VARIABLE_NESTING)) {
		BadRequest(string(what) + " is nested too deeply.");
	}
	auto document = QuackapiReadJson(text);
	if (!document) {
		BadRequest(string(what) + " is not valid JSON.");
	}
	return document;
}

//! The spec's "Serving over HTTP": a JSON object with query, operationName, variables and extensions.
GraphqlParameters ReadParameters(const GraphqlHttpRequest &request) {
	GraphqlParameters result;
	result.variables.kind = GraphqlValueKind::OBJECT;
	auto read_variables = [&](yyjson_val *json) {
		if (json && !yyjson_is_null(json)) {
			if (!yyjson_is_obj(json)) {
				BadRequest("\"variables\" must be an object.");
			}
			result.variables = FromJson(json);
		}
	};
	if (request.method == "GET") {
		for (auto &parameter : request.parameters) {
			if (parameter.first == "query") {
				result.query = parameter.second;
			} else if (parameter.first == "operationName") {
				result.operation_name = parameter.second;
			} else if (parameter.first == "variables" && !parameter.second.empty()) {
				auto document = ParseJson(parameter.second, "\"variables\"");
				read_variables(yyjson_doc_get_root(document.get()));
			}
		}
	} else {
		if (request.body.empty()) {
			BadRequest("The request body is empty. Send JSON like {\"query\": \"{ __typename }\"}.");
		}
		auto document = ParseJson(request.body, "The request body");
		auto root = yyjson_doc_get_root(document.get());
		if (!yyjson_is_obj(root)) {
			BadRequest("The request body must be a JSON object with a \"query\". Batches are not supported.");
		}
		auto query = yyjson_obj_get(root, "query");
		if (yyjson_is_str(query)) {
			result.query = Text(query);
		}
		auto name = yyjson_obj_get(root, "operationName");
		if (yyjson_is_str(name)) {
			result.operation_name = Text(name);
		} else if (name && !yyjson_is_null(name)) {
			BadRequest("\"operationName\" must be a string.");
		}
		read_variables(yyjson_obj_get(root, "variables"));
	}
	if (result.query.empty()) {
		BadRequest("\"query\" must be a string with a GraphQL document.");
	}
	if (result.query.size() > MAX_DOCUMENT_BYTES) {
		throw GraphqlException("The GraphQL document is longer than 64 KiB.", GraphqlLocation(), GRAPHQL_TOO_COMPLEX);
	}
	return result;
}

string ErrorsJson(const vector<GraphqlError> &errors) {
	string json = "\"errors\":[";
	for (idx_t i = 0; i < errors.size(); i++) {
		auto error = errors[i];
		error.message = QuackapiWithoutConnection(std::move(error.message));
		json += (i ? "," : "") + error.ToJson();
	}
	return json + "]";
}

Value Setting(ClientContext &context, const char *name) {
	Value value;
	context.TryGetCurrentSetting(name, value);
	return value;
}

idx_t LimitSetting(ClientContext &context, const char *name, idx_t of_route, idx_t otherwise) {
	if (of_route > 0) {
		return of_route;
	}
	auto value = Setting(context, name);
	return value.IsNull() ? otherwise : value.GetValue<uint64_t>();
}

GraphqlLimits LimitsOf(ClientContext &context, const QuackapiGraphqlRoute &endpoint) {
	GraphqlLimits limits;
	limits.max_depth = LimitSetting(context, "quackapi_graphql_max_depth", endpoint.max_depth, limits.max_depth);
	limits.max_rows = LimitSetting(context, "quackapi_graphql_max_rows", endpoint.max_rows, limits.max_rows);
	if (endpoint.introspection.empty()) {
		auto value = Setting(context, "quackapi_graphql_introspection");
		limits.introspection = value.IsNull() || value.GetValue<bool>();
	} else {
		limits.introspection = endpoint.introspection == "true";
	}
	return limits;
}

bool IsBuiltIn(const QuackapiGraphqlRoute &endpoint) {
	return endpoint.path == BUILT_IN;
}

//! A schema depends on what the endpoint shows, on the tables, and on which policies there are. It is made again when
//! any of them changes.
shared_ptr<const GraphqlSchema> SchemaOf(Connection &con, const QuackapiGraphqlRoute &endpoint, bool authenticated) {
	auto &state = QuackapiState::Get(*con.context->db);
	GraphqlEndpoint parts;
	parts.page_size = endpoint.limit;
	parts.authenticated = authenticated;
	parts.tables = endpoint.tables;
	parts.relations = state.Snapshot<QuackapiGraphqlRelation>();
	parts.live_routes = state.LiveRoutes();
	if (IsBuiltIn(endpoint) && GraphqlAllowsAll(*con.context)) {
		parts.tables.erase(std::remove_if(parts.tables.begin(), parts.tables.end(),
		                                  [](const QuackapiGraphqlTable &table) { return !table.is_route; }),
		                   parts.tables.end());
		for (auto &name : GraphqlAllTables(*con.context)) {
			parts.tables.push_back({name, {}, false});
		}
	}
	// Tenants have tables of the same names, and each its own.
	vector<string> key {QuackapiGetTenant(*con.context), std::to_string(parts.page_size), authenticated ? "1" : "0"};
	bool has_routes = false;
	for (auto &table : parts.tables) {
		key.push_back(table.is_route ? "c" : "t");
		key.push_back(table.name);
		has_routes = has_routes || table.is_route;
		for (auto write : table.writes) {
			key.push_back(std::to_string(static_cast<uint8_t>(write)));
		}
	}
	if (has_routes) {
		// The registry makes a new list when a route changes, and the schema holds on to the one it was made from.
		key.push_back(std::to_string(reinterpret_cast<uintptr_t>(parts.live_routes.get())));
	}
	for (auto &relation : parts.relations) {
		key.insert(key.end(), {"r", relation.name, relation.table, relation.target, relation.inverse});
		key.insert(key.end(), relation.columns.begin(), relation.columns.end());
		key.insert(key.end(), relation.target_columns.begin(), relation.target_columns.end());
	}
	for (auto &binding : state.Snapshot<QuackapiRowAccessBinding>()) {
		key.insert(key.end(), {"p", binding.table_name, binding.policy_name});
	}
	for (auto &binding : state.Snapshot<QuackapiMaskingBinding>()) {
		key.insert(key.end(), {"m", binding.table_name, binding.policy_name});
		key.insert(key.end(), {binding.column_name});
	}
	string text;
	for (auto &part : key) {
		text += std::to_string(part.size()) + ":" + part;
	}
	auto stamp = QuackapiHandlerCache::Stamp(con);
	auto schema = state.FindGraphqlSchema(text, stamp);
	if (!schema) {
		schema = GraphqlBuildSchema(con, parts);
		state.KeepGraphqlSchema(text, stamp, schema);
	}
	return schema;
}

//! Tables and columns, for scripts that have no use for the whole schema language.
string SchemaJson(const GraphqlSchema &schema, const string &mode, const string &route) {
	string json = "{\"mode\":" + GraphqlQuoteJson(mode);
	if (!route.empty()) {
		json += ",\"route\":" + GraphqlQuoteJson(route);
	}
	json += ",\"tables\":{";
	for (idx_t i = 0; i < schema.tables.size(); i++) {
		json += (i ? "," : "") + GraphqlQuoteJson(schema.tables[i].name) + ":[";
		auto &columns = schema.tables[i].shape.columns;
		for (idx_t c = 0; c < columns.size(); c++) {
			json += (c ? "," : "") + GraphqlQuoteJson(columns[c].name);
		}
		json += "]";
	}
	json += "}";
	if (!schema.routes.empty()) {
		json += ",\"routes\":[";
		for (idx_t i = 0; i < schema.routes.size(); i++) {
			json += (i ? "," : "") + GraphqlQuoteJson(schema.routes[i].call.route.name);
		}
		json += "]";
	}
	return json + "}";
}

GraphqlHttpResponse ServeSchema(Connection &con, const QuackapiGraphqlRoute &endpoint, GraphqlResource resource,
                                const GraphqlHttpRequest &request) {
	GraphqlHttpResponse response;
	if (!LimitsOf(*con.context, endpoint).introspection) {
		response.status = 404;
		response.body = "{\"detail\":\"Introspection is switched off for this API\"}";
		return response;
	}
	auto schema = SchemaOf(con, endpoint, request.authenticated);
	if (resource == GraphqlResource::SCHEMA_SDL) {
		response.content_type = "text/plain; charset=utf-8";
		response.body = schema->ToSdl();
		return response;
	}
	string mode = "route";
	if (IsBuiltIn(endpoint)) {
		mode = GraphqlAllowsAll(*con.context) ? "open" : endpoint.tables.empty() ? "disabled" : "allowlist";
	}
	response.body = SchemaJson(*schema, mode, IsBuiltIn(endpoint) ? string() : endpoint.name);
	return response;
}

} // namespace

bool GraphqlFindEndpoint(DatabaseInstance &db, const string &path, QuackapiGraphqlRoute &endpoint,
                         GraphqlResource &resource) {
	string base = path;
	while (base.size() > 1 && base.back() == '/') {
		base.pop_back();
	}
	auto &state = QuackapiState::Get(db);
	auto find = [&](const string &candidate, GraphqlResource found) {
		if (candidate == BUILT_IN) {
			endpoint = QuackapiGraphqlRoute();
			endpoint.name = "graphql";
			endpoint.path = BUILT_IN;
			endpoint.tables = state.Snapshot<QuackapiGraphqlTable>();
		} else if (!state.GetGraphqlRoute(candidate, endpoint)) {
			return false;
		}
		resource = found;
		return true;
	};
	const std::pair<const char *, GraphqlResource> SUFFIXES[] = {{"", GraphqlResource::ENDPOINT},
	                                                             {"/schema", GraphqlResource::SCHEMA_JSON},
	                                                             {"/schema.graphql", GraphqlResource::SCHEMA_SDL}};
	for (auto &suffix : SUFFIXES) {
		if (StringUtil::EndsWith(base, suffix.first) &&
		    find(base.substr(0, base.size() - string(suffix.first).size()), suffix.second)) {
			return true;
		}
	}
	return false;
}

bool GraphqlAllowsAll(ClientContext &context) {
	auto value = Setting(context, "quackapi_graphql_allow_all");
	return !value.IsNull() && value.GetValue<bool>();
}

//! Without quackapi's own tables: they hold answers that were meant for one caller, and queued work.
vector<string> GraphqlAllTables(ClientContext &context) {
	Connection con(*context.db);
	auto result =
	    con.Query("SELECT table_name FROM duckdb_tables() WHERE database_name = current_database() AND "
	              "schema_name = 'main' AND NOT internal AND NOT temporary AND "
	              "table_name NOT IN ('quackapi_async_jobs', 'quackapi_idempotency_keys', 'quackapi_jobs') UNION ALL "
	              "SELECT view_name FROM duckdb_views() WHERE database_name = current_database() AND "
	              "schema_name = 'main' AND NOT internal AND NOT temporary ORDER BY 1");
	if (result->HasError()) {
		result->GetErrorObject().Throw();
	}
	vector<string> names;
	while (auto chunk = result->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			names.push_back(chunk->GetValue(0, row).ToString());
		}
	}
	return names;
}

GraphqlHttpResponse GraphqlServe(DatabaseInstance &db, const QuackapiGraphqlRoute &endpoint, GraphqlResource resource,
                                 const GraphqlHttpRequest &request) {
	Connection con(db);
	QuackapiSetNesting(con, request.nesting);
	QuackapiEnterTenant(con, request.tenant_database);
	QuackapiQueryDeadline deadline(con, request.query_timeout_ms);
	if (request.querying) {
		request.querying(deadline);
	}
	if (resource != GraphqlResource::ENDPOINT) {
		return ServeSchema(con, endpoint, resource, request);
	}
	GraphqlHttpResponse response;
	const bool new_type = StringUtil::Contains(StringUtil::Lower(request.accept), RESPONSE_TYPE);
	if (new_type) {
		response.content_type = RESPONSE_TYPE;
	}
	// A client that asks for the newer media type can tell a refused document from the status. The older one always
	// gets 200, except for a request that is not GraphQL over HTTP at all.
	bool well_formed = false;
	bool started = false;
	vector<GraphqlError> errors;
	try {
		auto parameters = ReadParameters(request);
		well_formed = true;
		auto document = GraphqlParse(parameters.query);
		auto schema = SchemaOf(con, endpoint, request.authenticated);
		if (schema->tables.empty() && schema->routes.empty()) {
			throw GraphqlException(
			    endpoint.tables.empty()
			        ? "This GraphQL API has no tables yet. Add one with CREATE GRAPHQL FOR TABLE <table>."
			        : "This GraphQL API has no tables you can read.",
			    GraphqlLocation(), GRAPHQL_VALIDATION_FAILED);
		}
		GraphqlExecution execution {request.authenticated,
		                            request.claims,
		                            LimitsOf(*con.context, endpoint),
		                            endpoint.limit,
		                            request.max_response_bytes,
		                            request.hide_errors,
		                            [&]() { return deadline.Expired(); },
		                            request.call_route,
		                            {}};
		auto operation = GraphqlPrepareOperation(*schema, document, parameters.operation_name, parameters.variables,
		                                         execution.limits);
		if (operation.is_mutation && request.method == "GET") {
			response.status = 405;
			throw GraphqlException("A mutation has to be sent with POST.", GraphqlLocation(), GRAPHQL_BAD_USER_INPUT);
		}
		started = true;
		auto data = GraphqlExecute(con, *schema, operation, execution);
		response.body =
		    "{" + (execution.errors.empty() ? string() : ErrorsJson(execution.errors) + ",") + "\"data\":" + data + "}";
		return response;
	} catch (GraphqlException &ex) {
		errors = std::move(ex.errors);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		auto text = error.RawMessage();
		if (deadline.Expired()) {
			text = "The query took longer than this server allows.";
		} else {
			fprintf(stderr, "quackapi: internal error: %s\n", text.c_str());
			text = request.hide_errors ? "Internal Server Error" : QuackapiWithoutSql(text);
		}
		errors = {{text, GraphqlLocation(), string(), deadline.Expired() ? GRAPHQL_TIMEOUT : GRAPHQL_EXECUTION_FAILED}};
	}
	if (response.status == 200 && !started && (new_type || !well_formed)) {
		response.status = 400;
	}
	response.body = "{" + ErrorsJson(errors) + (started ? ",\"data\":null" : "") + "}";
	return response;
}

string GraphqlPageHtml() {
	return R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>quackapi — GraphQL</title>
  <link rel="stylesheet" href="https://unpkg.com/graphiql@3.8.3/graphiql.min.css"
    integrity="sha384-Mq3vbRBY71jfjQAt/DcjxUIYY33ksal4cgdRt9U/hNPvHBCaT2JfJ/PTRiPKf0aM" crossorigin="anonymous" />
  <style>
    body { margin: 0; }
    #graphiql { height: 100vh; }
  </style>
</head>
<body>
  <div id="graphiql">Loading…</div>
  <script src="https://unpkg.com/react@18.3.1/umd/react.production.min.js"
    integrity="sha384-DGyLxAyjq0f9SPpVevD6IgztCFlnMF6oW/XQGmfe+IsZ8TqEiDrcHkMLKI6fiB/Z" crossorigin="anonymous"></script>
  <script src="https://unpkg.com/react-dom@18.3.1/umd/react-dom.production.min.js"
    integrity="sha384-gTGxhz21lVGYNMcdJOyq01Edg0jhn/c22nsx0kyqP0TxaV5WVdsSH1fSDUf5YJj1" crossorigin="anonymous"></script>
  <script src="https://unpkg.com/graphiql@3.8.3/graphiql.min.js"
    integrity="sha384-HbRVEFG0JGJZeAHCJ9Xm2+tpknBQ7QZmNlO/DgZtkZ0aJSypT96YYGRNod99l9Ie" crossorigin="anonymous"></script>
  <script>
    // The page is served from the endpoint's own path, wherever a proxy has put it.
    ReactDOM.createRoot(document.getElementById("graphiql")).render(
      React.createElement(GraphiQL, {
        fetcher: GraphiQL.createFetcher({ url: window.location.pathname }),
        isHeadersEditorEnabled: true
      })
    );
  </script>
</body>
</html>
)HTML";
}

} // namespace duckdb
