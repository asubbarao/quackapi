#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

namespace duckdb {
class Connection;

//! Runs `SELECT <expressions>` handlers that read nothing, such as `SELECT 'world' AS msg`.
//!
//! DuckDB's own binder resolves names, types, casts, parameters and macros, and its own expression
//! executor computes the row. What is skipped is the optimizer, the physical plan and the task
//! scheduler, which cannot change a single row of scalar expressions but cost more than computing it.
struct QuackapiDirectSelect {
	//! Whether the parsed statement has the right shape. Binding can still rule it out.
	static bool IsCandidate(const SQLStatement &statement);

	//! The statement's result, or null when DuckDB must run it: the statement reads something, calls a
	//! function that is not known to be pure, failed, or something is observing queries.
	//! Only an interrupt is reported as an error result, because running it again would lose it.
	//! `applicable` is cleared when the statement can never run this way.
	static unique_ptr<QueryResult> TryRun(Connection &con, const SQLStatement &statement,
	                                      const identifier_map_t<BoundParameterData> &parameters, bool &applicable);
};

} // namespace duckdb
