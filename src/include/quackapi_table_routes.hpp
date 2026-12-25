#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include "quackapi_validation.hpp"

#include <functional>

namespace duckdb {

class ClientContext;
class Connection;
class DatabaseInstance;
class QueryResult;
struct QuackapiParamSpec;
struct QuackapiRoute;

enum class QuackapiTableOperation : uint8_t { LIST, GET, CREATE, REPLACE, UPDATE, REMOVE };

//! Marks a route made by CREATE API FOR TABLE. Which filters, sort columns and body fields a request may use, and so
//! the SQL it runs, is decided per request from the table's columns at that moment.
struct QuackapiTableApi {
	string table;
	string key;
	//! The parameter that holds the key, when it is not the one in the path, which has the name of the column.
	string key_parameter;
	QuackapiTableOperation operation = QuackapiTableOperation::LIST;
};

//! The routes for one table: list and get, plus one for each operation in `writes`. Throws when the table cannot serve
//! them.
vector<QuackapiRoute> QuackapiMakeTableRoutes(Connection &con, const string &table, const string &base_path,
                                              const string &key, const vector<QuackapiTableOperation> &writes);

//! Whether the route changes the table.
bool QuackapiTableRouteWrites(const QuackapiTableApi &api);

//! The statement a write route runs when a request sends every column, for the table as `context` sees it now, before
//! any policy is applied, and the column that each of its parameters is for. Throws when the table no longer takes such
//! a write.
string QuackapiTableWriteSql(ClientContext &context, const QuackapiTableApi &api,
                             unordered_map<string, string> &parameter_columns);

//! False when policies refuse every request to a write route, whatever it sends.
bool QuackapiTableWriteAllowed(DatabaseInstance &db, const QuackapiTableApi &api, bool authenticated,
                               const string &tenant_database);

//! The parts of a request that decide the SQL of a table route.
struct QuackapiTableRequest {
	const vector<std::pair<string, string>> &query;
	const string &body;
	bool json_body;
	bool authenticated;
	const unordered_map<string, string> &claims;
};

//! What to run for a request, or the error to answer with when `status` is set.
struct QuackapiTablePlan {
	//! Holds only names that are columns of the table; every value a client sent is a parameter.
	string sql;
	vector<QuackapiParamSpec> params;
	vector<std::pair<string, string>> values;
	//! Set when `sql` returns no row: read the row with this in the same transaction. See QuackapiRunTableUpdate.
	string read_back_sql;
	int status = 0;
	string error_body;
	//! What `error_body` says when `status` is 422.
	vector<QuackapiValidationIssue> issues;
};

//! Check a request against the table and write its SQL, with row access and masking policies applied.
QuackapiTablePlan QuackapiPlanTableRequest(Connection &con, const QuackapiRoute &route,
                                           const vector<std::pair<string, string>> &path_params,
                                           const QuackapiTableRequest &request);

//! Run an update that cannot use RETURNING, then read the row back and commit. DuckDB rewrites a row that an update
//! returns, and refuses to when a foreign key in another table refers to the row. Undone when the caller may not see
//! the row it wrote.
unique_ptr<QueryResult> QuackapiRunTableUpdate(Connection &con, const string &sql, const string &read_back_sql,
                                               const identifier_map_t<BoundParameterData> &values,
                                               const unordered_map<string, string> &claims,
                                               const std::function<bool()> &stop);

//! The write and the read back alone, inside the transaction the caller began.
unique_ptr<QueryResult> QuackapiRunTableWrite(Connection &con, const string &sql, const string &read_back_sql,
                                              const identifier_map_t<BoundParameterData> &values,
                                              const unordered_map<string, string> &claims);

//! Run one statement. Its `$claims_*` parameters take the verified claims, and a claim nobody made is NULL.
unique_ptr<QueryResult> QuackapiRunWithParameters(Connection &con, const string &sql,
                                                  const identifier_map_t<BoundParameterData> &values,
                                                  const unordered_map<string, string> &claims);

//! Map a constraint or policy failure of a table route to the client's error. False when it is not one.
bool QuackapiTableError(QueryResult &result, int &status, string &body);

//! One query parameter or body field, for OpenAPI.
struct QuackapiTableField {
	string name;
	LogicalType type;
	string description;
	bool nullable = false;
	bool required = false;
};

struct QuackapiTableDescription {
	vector<QuackapiTableField> columns;
	//! Query parameters of a list route besides limit and offset.
	vector<QuackapiTableField> query;
	//! Body fields of a create, replace or update route.
	vector<QuackapiTableField> body;
};

QuackapiTableDescription QuackapiDescribeTableRoute(Connection &con, const QuackapiTableApi &api);

} // namespace duckdb
