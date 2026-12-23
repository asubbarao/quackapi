#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

namespace duckdb {
class Connection;

//! Runs two shapes of handler without DuckDB's optimizer, physical plan and task scheduler, which cost
//! more than the work itself: `SELECT <expressions>`, which reads nothing, and
//! `SELECT <expressions> FROM <table> WHERE <indexed column> = <value> [AND ...] [LIMIT n]`.
//!
//! DuckDB's own binder resolves names, types, casts, parameters and macros, its own index scan finds the
//! rows the transaction can see, and its own expression executor filters and computes them.
struct QuackapiDirectSelect {
	//! Whether the parsed statement has the right shape. Binding can still rule it out.
	static bool IsCandidate(const SQLStatement &statement);

	//! The statement's result, or null when DuckDB must run it: it needs more than an index lookup, calls a
	//! function that is not known to be pure, failed, or something is observing queries.
	//! Only an interrupt is reported as an error result, because running it again would lose it.
	//! `applicable` is cleared when the statement can never run this way.
	static unique_ptr<QueryResult> TryRun(Connection &con, const SQLStatement &statement,
	                                      const identifier_map_t<BoundParameterData> &parameters, bool &applicable);
};

} // namespace duckdb
