#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include <functional>

namespace duckdb {

class Connection;
class ErrorData;
class QueryResult;

//! True when DuckDB rolled the statement back because another transaction changed the same data first, or
//! because another transaction held an attached SQLite file.
bool QuackapiIsWriteConflict(const ErrorData &error_data);

//! Execute a route handler through `execute`, which runs `sql` once with `values`. DuckDB does not wait for a row
//! another transaction is writing: it fails the later statement and rolls it back. Such a handler is run again, after a
//! short randomized wait, until it succeeds, fails for another reason, `stop` answers true, or
//! QUACKAPI_WRITE_CONFLICT_RETRY_MS has passed; then the conflict is the result.
//!
//! Only a handler whose effects are all undone by the rollback is run again. One that calls out (quackapi_post,
//! quackapi_selfdispatch, a table function that is not a table scan, …) runs once, and its conflict is returned.
unique_ptr<QueryResult> QuackapiExecuteHandler(Connection &con, const string &sql,
                                               const identifier_map_t<BoundParameterData> &values,
                                               const std::function<unique_ptr<QueryResult>()> &execute,
                                               const std::function<bool()> &stop);

//! One statement of a transaction, with the values it ran with.
struct QuackapiRanStatement {
	string sql;
	identifier_map_t<BoundParameterData> values;
};

//! The same for `execute` that runs a whole transaction. It clears `ran`, then adds every statement it runs, and all
//! of them have to be safe to run again.
unique_ptr<QueryResult> QuackapiExecuteTransaction(Connection &con, const vector<QuackapiRanStatement> &ran,
                                                   const std::function<unique_ptr<QueryResult>()> &execute,
                                                   const std::function<bool()> &stop);

} // namespace duckdb
