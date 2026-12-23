#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

namespace duckdb {
class Connection;
class QueryResult;
class SQLStatement;

//! A handler that is nothing but one Postgres, MySQL or SQLite statement:
//!   SELECT * FROM postgres_query('<attached db>', '<sql>' [, params := row(...)] [, use_transaction := <bool>])
//!   SELECT * FROM mysql_query('<attached db>', '<sql>' [, params := row(...)])
//!   SELECT * FROM sqlite_query('<attached db>', '<sql>' [, params := row(...)])
//! In place of the star, the select list may name the statement's columns, cast them to built-in types and
//! rename them, as in `SELECT id::BIGINT AS id, name FROM ...`: sqlite_query returns every column as text.
//!
//! Such a handler gives DuckDB nothing to plan, so a request calls DuckDB's own postgres_query function directly
//! instead of planning, optimizing and scheduling a query around it. It also borrows its Postgres connection
//! outside DuckDB's transaction manager, which resets a connection (one or two round trips) while holding a lock
//! that every other Postgres request in the process needs.
//!
//! What Postgres sees is what it sees from a planned handler: a connection from the attached database's pool, the
//! attached isolation level and access mode, BEGIN ... COMMIT around the statement unless the handler says
//! use_transaction := false, and DISCARD ALL before another request can use the connection.
struct QuackapiPostgresCall {
	//! One value of row(...): a handler parameter or a constant, optionally cast.
	struct Argument {
		//! Empty for a constant.
		Identifier parameter;
		Value constant;
		//! INVALID when the handler does not cast.
		LogicalType cast_type = LogicalType(LogicalTypeId::INVALID);
	};

	//! One item of a select list other than the star: a column of the function's result, optionally cast or renamed.
	struct Column {
		Identifier source;
		Identifier name;
		//! INVALID when the handler does not cast.
		LogicalType cast_type = LogicalType(LogicalTypeId::INVALID);
	};

	//! "postgres", "mysql" or "sqlite": the extensions name their functions alike.
	string extension;
	//! Empty for `SELECT *`.
	vector<Column> columns;
	string database;
	string sql;
	vector<Argument> arguments;
	bool has_params = false;
	bool use_transaction = true;

	//! The call `statement` consists of, or nullptr when it has any other shape, or when the attached pool has a
	//! hard connection limit, which only DuckDB's transaction manager waits for.
	static shared_ptr<const QuackapiPostgresCall> TryCreate(Connection &con, const SQLStatement &statement);

	//! Run it. Returns nullptr when it stopped before Postgres executed the statement, for whatever reason: the
	//! caller then plans the handler as usual, which reports the error or, after Postgres dropped an idle
	//! connection, succeeds on a new one.
	unique_ptr<QueryResult> TryExecute(Connection &con, const identifier_map_t<BoundParameterData> &values) const;
};

} // namespace duckdb
