#pragma once

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

namespace duckdb {
class Connection;

//! One read transaction for the steps of a request, where each would otherwise open and commit its own.
//! Rolled back unless committed. A query run meanwhile ends it early, and later steps open their own.
class QuackapiRequestTransaction {
public:
	QuackapiRequestTransaction() = default;
	QuackapiRequestTransaction(const QuackapiRequestTransaction &) = delete;
	QuackapiRequestTransaction &operator=(const QuackapiRequestTransaction &) = delete;
	~QuackapiRequestTransaction();

	void Begin(Connection &con);
	void Commit();
	void Rollback();

private:
	Connection *connection = nullptr;
};

//! What a directly run statement returned, or the interrupt that stopped it.
struct QuackapiDirectResult {
	ErrorData error;
	vector<Identifier> names;
	vector<LogicalType> types;

	//! The next rows, or null after the last. Valid until the next call.
	optional_ptr<DataChunk> Next();
	//! Whether it read a table.
	bool IsLookup() const {
		return rows != nullptr;
	}

private:
	friend struct QuackapiDirectSelect;
	//! The rows of a lookup. Without them, `chunk` is the one row of a statement that reads nothing.
	unique_ptr<ColumnDataCollection> rows;
	ColumnDataScanState scan;
	bool done = false;
	//! What that one row may still point into, so `chunk` comes last.
	shared_ptr<Binder> binder;
	unique_ptr<LogicalOperator> plan;
	unique_ptr<ExpressionExecutor> executor;
	DataChunk chunk;
};

//! Runs two shapes of handler without DuckDB's optimizer, physical plan and task scheduler, which cost
//! more than the work itself: `SELECT <expressions>`, which reads nothing, and
//! `SELECT <expressions> FROM <table> WHERE <indexed column> = <value> [AND ...] [LIMIT n]`.
//!
//! DuckDB's own binder resolves names, types, casts, parameters and macros, its own index scan finds the
//! rows the transaction can see, and its own expression executor filters and computes them.
struct QuackapiDirectSelect {
	//! Why the parsed statement has the wrong shape, or null. Binding can still rule it out.
	static const char *Obstacle(const SQLStatement &statement);

	//! Why the statement cannot run this way, or empty when it can, judged with sample values of these parameter
	//! types. Throws what binding throws. The values of a request can still make DuckDB run it, for example when they
	//! match more rows than an index lookup is good for.
	static string Describe(Connection &con, const SQLStatement &statement,
	                       const case_insensitive_map_t<LogicalType> &types, bool &reads_table);

	//! The statement's result, or null when DuckDB must run it: it needs more than an index lookup, calls a
	//! function that is not known to be pure, failed, or something is observing queries.
	//! Only an interrupt is reported as an error, because running it again would lose it.
	//! `applicable` is cleared when the statement can never run this way.
	static unique_ptr<QuackapiDirectResult> TryRun(Connection &con, const SQLStatement &statement,
	                                               const identifier_map_t<BoundParameterData> &parameters,
	                                               bool &applicable);
};

} // namespace duckdb
