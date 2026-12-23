#pragma once

#include "quackapi_graphql.hpp"
#include "quackapi_graphql_operation.hpp"

#include <functional>

namespace duckdb {

class Connection;

//! Who asks, and how much a request may use.
struct GraphqlExecution {
	bool authenticated = false;
	//! Verified claims, for the $claims_* of policies.
	const unordered_map<string, string> &claims;
	GraphqlLimits limits;
	//! Rows of a list that has no `limit`.
	idx_t page_size = 100;
	idx_t max_response_bytes = 16 * 1024 * 1024;
	//! Say "Internal Server Error" where DuckDB's own words would go.
	bool hide_errors = false;
	//! True once the request is out of time or its client has left.
	std::function<bool()> stop;
	GraphqlRouteRunner call_route;
	//! What went wrong in fields that answer null while the rest is answered.
	vector<GraphqlError> errors;
};

//! Answer an operation: the response's `data` as JSON. The tables of a query are
//! read by one SQL statement, however deep it nests. A mutation's writes run in order inside one transaction, which any
//! error undoes. Routes run one after the other, each like a request of its own. Throws GraphqlException.
string GraphqlExecute(Connection &con, const GraphqlSchema &schema, const GraphqlOperation &operation,
                      GraphqlExecution &execution);

//! The answer to __schema or __type as JSON.
string GraphqlIntrospect(const GraphqlSchema &schema, const GraphqlSelected &selected, idx_t max_bytes);

} // namespace duckdb
