#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include <chrono>
#include <mutex>

namespace duckdb_re2 {
class RE2;
}

namespace duckdb {
class ClientContext;
class Connection;
class QueryResult;
class SQLStatement;

//! Postgres and MySQL connections that direct handlers have finished with and the next request may take.
//!
//! Giving a connection back to the extension's pool after every request resets it, which is one round trip to
//! Postgres (DISCARD ALL) and three to MySQL, more than the handler's own statement costs. A connection kept here
//! skips that, as the pools of most database drivers do. Only a connection that a request gave back less than IDLE
//! ago is used again. One that waited longer goes back to the extension's pool when the next request comes, and is
//! reset and checked there. So does one that is older than LIFETIME or whose request failed, and all of them do on
//! quackapi_stop() and when the pool gets a hard limit, which a waiting connection would count against.
class QuackapiKeptConnections {
public:
	using Clock = std::chrono::steady_clock;
	static constexpr std::chrono::seconds IDLE = std::chrono::seconds(5);
	static constexpr std::chrono::seconds LIFETIME = std::chrono::seconds(300);
	static constexpr idx_t MAX_KEPT = 256;

	struct Kept {
		//! "postgres" or "mysql", the attached database's name, and its catalog's oid: a database attached again
		//! under the same name has a new pool, where an old connection id means nothing or another connection.
		string extension;
		string database;
		idx_t catalog = 0;
		uint64_t id = 0;
		Clock::time_point pinned;
		Clock::time_point given;
	};

	//! A connection for that database, most recently used first. Those that waited too long are moved to `expired`,
	//! for the caller to give back to the pool.
	bool Take(const string &extension, const string &database, idx_t catalog, Kept &result, vector<Kept> &expired);
	//! False when it is too old or there is no room, and the caller gives it back to the pool.
	bool Give(Kept kept);
	bool Any();
	//! Everything that is waiting, for the caller to give back to the pool.
	vector<Kept> TakeAll();
	//! Gives every waiting connection back to its extension's pool.
	void CloseAll(ClientContext &context);

private:
	std::mutex mutex;
	vector<Kept> waiting;
};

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
//! attached isolation level and access mode, and BEGIN ... COMMIT around the statement unless the handler says
//! use_transaction := false. The connection is kept for the next request without a reset (QuackapiKeptConnections)
//! unless the statement's text suggests that it changes the session, or quackapi_keep_database_sessions is off.
struct QuackapiPostgresCall {
	//! One value of row(...): a handler parameter or a constant, optionally cast.
	struct Argument {
		//! Empty for a constant.
		Identifier parameter;
		Value constant;
		//! INVALID when the handler does not cast.
		LogicalType cast_type = LogicalType(LogicalTypeId::INVALID);
	};

	//! One item of a select list other than the star: a column of the function's result, optionally cast or renamed,
	//! or all the columns that a COLUMNS('pattern') names, optionally cast.
	struct Column {
		//! Set for `COLUMNS('pattern')`: every column of the result whose name the pattern matches, under its own
		//! name. `source` and `name` are then unused.
		shared_ptr<const duckdb_re2::RE2> pattern;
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
	//! False when the statement's text mentions something that outlives the statement in its session (a setting,
	//! a user variable, a temporary table, an advisory lock) or calls a function that is not known to be harmless,
	//! such as one of the user's own. Its connection is then reset after every request.
	bool leaves_session_alone = true;

	//! The call `statement` consists of, or nullptr when it has any other shape, or when the attached pool has a
	//! hard connection limit, which only DuckDB's transaction manager waits for.
	static shared_ptr<const QuackapiPostgresCall> TryCreate(Connection &con, const SQLStatement &statement);

	//! Run it. Returns nullptr when it stopped before Postgres executed the statement, for whatever reason: the
	//! caller then plans the handler as usual, which reports the error or, after Postgres dropped an idle
	//! connection, succeeds on a new one.
	//! `kept` is where the connection may wait for the next request, or nullptr to reset it after this one.
	unique_ptr<QueryResult> TryExecute(Connection &con, const identifier_map_t<BoundParameterData> &values,
	                                   QuackapiKeptConnections *kept = nullptr) const;
};

} // namespace duckdb
