#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_limits.hpp"
#include "quackapi_route_call.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

class ClientContext;
class DatabaseInstance;
class ExtensionLoader;

//! What a route said when a field of a query called it.
struct GraphqlRouteAnswer {
	//! Not empty when the arguments do not address the route. Nothing ran then.
	string error;
	int status = 0;
	string body;
};
using GraphqlRouteRunner =
    std::function<GraphqlRouteAnswer(const QuackapiRouteCall &route, duckdb_yyjson::yyjson_val *arguments)>;

//! A GraphQL endpoint: a CREATE GRAPHQL ROUTE, or /graphql with the tables of CREATE GRAPHQL FOR TABLE. Which SQL runs
//! is decided by quackapi_graphql_execute.hpp; this is the part that speaks HTTP.
struct GraphqlHttpRequest {
	string method;
	string content_type;
	string accept;
	string body;
	//! Of the URL: query, variables, operationName.
	vector<std::pair<string, string>> parameters;
	//! Whether credentials were checked and accepted, and the claims they carry.
	bool authenticated = false;
	unordered_map<string, string> claims;
	int64_t query_timeout_ms = 30000;
	idx_t max_response_bytes = 16 * 1024 * 1024;
	//! Keep DuckDB's own words about a failure out of the answer.
	bool hide_errors = false;
	//! Called when the request's SQL starts, so that it can be cancelled.
	std::function<void(QuackapiQueryDeadline &)> querying;
	//! Runs a route of the endpoint for whoever sent this request.
	GraphqlRouteRunner call_route;
	//! In-process calls enclosing this request.
	QuackapiNesting nesting;
	//! The caller's own database (QuackapiAuthResult::tenant_database).
	string tenant_database;
};

struct GraphqlHttpResponse {
	int status = 200;
	string content_type = "application/json";
	string body;
};

enum class GraphqlResource : uint8_t {
	//! The endpoint itself.
	ENDPOINT,
	//! <path>/schema: tables and columns as JSON.
	SCHEMA_JSON,
	//! <path>/schema.graphql: the schema definition language.
	SCHEMA_SDL
};

//! The endpoint `path` belongs to, if any. The built-in one has the name "graphql".
bool GraphqlFindEndpoint(DatabaseInstance &db, const string &path, QuackapiGraphqlRoute &endpoint,
                         GraphqlResource &resource);

//! Answers a query, a mutation, or a request for the schema.
GraphqlHttpResponse GraphqlServe(DatabaseInstance &db, const QuackapiGraphqlRoute &endpoint, GraphqlResource resource,
                                 const GraphqlHttpRequest &request);

//! GraphiQL, which talks to the path it is served from.
string GraphqlPageHtml();

//! Every table and view of the current database's main schema.
vector<string> GraphqlAllTables(ClientContext &context);
//! SET GLOBAL quackapi_graphql_allow_all
bool GraphqlAllowsAll(ClientContext &context);

//! `CREATE [OR REPLACE] GRAPHQL FOR TABLE <table> [WRITABLE [(CREATE, UPDATE, DELETE)]] [, …]`
//! `DROP GRAPHQL FOR TABLE <table> [, …]`
//! `CREATE [OR REPLACE] GRAPHQL FOR ROUTE <route> [, …]`, `DROP GRAPHQL FOR ROUTE <route> [, …]`
//! `DROP GRAPHQL ALL`
//! `CREATE [OR REPLACE] GRAPHQL ROUTE <name> POST '<path>' FROM <table> [WRITABLE …] | ROUTE <route> [, …] [REQUIRE
//! <auth>] [SCOPE '<scopes>'] [LIMIT n]
//!      [WITH (max_depth = n, max_rows = n, introspection = true|false)]`
//! `DROP GRAPHQL ROUTE <name>`
//! `CREATE [OR REPLACE] GRAPHQL RELATION <name> ON <table> (<columns>) REFERENCES <table> (<columns>) [INVERSE <name>]`
//! `DROP GRAPHQL RELATION <name> ON <table>`
ParserExtension GraphqlDdlParserExtension();

//! quackapi_graphql_tables(), quackapi_graphql_relations() and quackapi_graphql_routes(), and the settings.
void RegisterQuackapiGraphql(ExtensionLoader &loader);

} // namespace duckdb
