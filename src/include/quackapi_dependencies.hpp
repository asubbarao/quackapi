#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"

#include "quackapi_state.hpp"

namespace duckdb {

class ClientContext;
class Connection;
class DatabaseInstance;
class ExtensionLoader;

//! SQL that quackapi runs for requests: a route, a stream, a middleware, an error handler, the user query of a
//! BASIC scheme or a GraphQL mount.
struct QuackapiHandler {
	string kind;
	string name;
	//! Empty for what is not on a path of its own.
	string method;
	string path;
	string sql;
	//! False when row policies see its requests as signed out.
	bool authenticated = false;
	//! Its callers each have a database of their own. It is planned in `tenant_database`, any one of those.
	bool has_tenants = false;
	string tenant_database;
	//! Only routes run behind group middleware.
	string group_name;
	vector<QuackapiParamSpec> params;
	string body_type;
	bool body_blob = false;
	bool body_rows = false;
	string body_columns;
	//! The columns that RETURNS declares.
	vector<QuackapiReturnColumn> returns;
	//! Set for a route of CREATE API FOR TABLE. Those that write make their SQL from the table as it is now.
	shared_ptr<const QuackapiTableApi> table_api;
};

//! Every registered handler, in the order of the listing functions.
vector<QuackapiHandler> QuackapiRegisteredHandlers(DatabaseInstance &db);

//! One table column (or a whole table, view, macro or function when column_name is empty) that a handler uses.
struct QuackapiDependency {
	string object_type;
	string database_name;
	string schema_name;
	string object_name;
	string column_name;
	bool write = false;
};

struct QuackapiColumnShape {
	string name;
	LogicalType type;
};

enum class QuackapiPlanStatus : uint8_t {
	OK,
	BROKEN,
	//! Whether it works depends on the request
	UNKNOWN
};

//! What DuckDB's binder says about a handler. Nothing is executed.
struct QuackapiHandlerPlan {
	QuackapiPlanStatus status = QuackapiPlanStatus::OK;
	string detail;
	vector<QuackapiColumnShape> answer;
	vector<QuackapiColumnShape> parameters;
	vector<QuackapiDependency> dependencies;
	//! Databases that running it would change.
	vector<string> modified_databases;
	//! A SELECT that changes no database. Functions with effects of their own are in outside_functions.
	bool read_only = false;
	//! It writes a file, changes a setting, attaches a database or keeps a secret, so running it on a copy of the
	//! database would not contain it.
	bool leaves_database = false;
	//! Functions that may do more than compute an answer: from an extension that is not part of DuckDB, or
	//! one that changes settings or files.
	vector<string> outside_functions;
};

//! The SQL a request to the handler runs: row policies applied (when `policies`) and $body typed. False with an error
//! when every request would fail before its SQL runs.
bool QuackapiRequestSql(Connection &requests, const QuackapiHandler &handler, bool policies, string &sql,
                        string &error);

//! While alive, `context` finds unqualified names like a connection that has just been opened for a request.
class QuackapiFreshSearchPath {
public:
	QuackapiFreshSearchPath(ClientContext &context, const string &tenant_database);
	~QuackapiFreshSearchPath();
	QuackapiFreshSearchPath(const QuackapiFreshSearchPath &) = delete;
	QuackapiFreshSearchPath &operator=(const QuackapiFreshSearchPath &) = delete;

private:
	ClientData &data;
	unique_ptr<CatalogSearchPath> other;
};

//! Plans the SQL of QuackapiRequestSql in the active transaction of `context`, so a migration that is not committed
//! yet counts, but finds names the way a request does, without the USE and temporary tables of `context`.
QuackapiHandlerPlan QuackapiPlanHandler(ClientContext &context, const QuackapiHandler &handler, const string &sql);

//! Whether a request to the route changes nothing: neither data nor anything a function in it could reach, such as
//! another server or a program. False when that is not known.
bool QuackapiRouteOnlyReads(Connection &con, const QuackapiRoute &route);

//! quackapi_route_dependencies() and quackapi_check().
void RegisterQuackapiDependencyFunctions(ExtensionLoader &loader);

} // namespace duckdb
