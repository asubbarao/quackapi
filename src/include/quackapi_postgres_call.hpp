#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace duckdb_re2 {
class RE2;
}

namespace duckdb {
class AttachedDatabase;
class ClientContext;
class DatabaseInstance;
class QueryResult;
class SQLStatement;

//! Postgres and MySQL connections that direct handlers have finished with and the next request may take.
//!
//! Giving a connection back to the extension's pool after every request resets it, which is one round trip to
//! Postgres (DISCARD ALL) and three to MySQL, more than the handler's own statement costs. A connection kept here
//! skips that, as the pools of most database drivers do. Only a connection that a request gave back less than IDLE
//! ago is used again. One that waited longer goes back to the extension's pool, and is reset and checked there. So does
//! one that is older than LIFETIME or whose request failed, and all of them do on quackapi_stop() and when the pool
//! gets a hard limit, which a waiting connection would count against.
//!
//! A server has a thread for that (Tend): resetting a connection whose host is gone can take minutes, which no request
//! may have to wait for, least of all one for another database.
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
		//! How long its server lets a statement run, in milliseconds. 0 when no limit was sent.
		int64_t limit_ms = 0;
		//! Names of the statements that Postgres has prepared in this session. See QuackapiPostgresCall::prepared_name.
		unordered_set<string> prepared;
		Clock::time_point pinned;
		Clock::time_point given;
	};

	//! A connection for that database with that limit, most recently used first. Without a server, those that waited
	//! too long are moved to `expired`, for the caller to give back to the pool. So is one with another limit when
	//! there is no other: the reset undoes its limit, and routes with different limits need no more connections than
	//! others.
	bool Take(const string &extension, const string &database, idx_t catalog, int64_t limit_ms, Kept &result,
	          vector<Kept> &expired);
	//! False when it is too old or `most` connections of its database wait already, and the caller gives it back
	//! to the pool.
	//!
	//! WHY no more: a waiting connection is still one of its pool's, and a pool whose connections are all out opens
	//! a new one for every request and closes it afterwards. With half of the pool waiting here, the other half is
	//! there for requests that this class never sees: handlers over attached tables. Without it such a route went
	//! from 2,290 to 540 requests a second once another route had filled this.
	bool Give(Kept kept, idx_t most);
	//! Called now and then by a server's thread, between Attend(1) and Attend(-1): gives back connections that waited
	//! too long, and has the extensions forget the tables they remember, which may have changed in the other database.
	void Tend(DatabaseInstance &db, const std::atomic<bool> &stopping);
	void Attend(int servers) {
		attendants += servers;
	}
	//! Has DuckDB's Postgres and MySQL extensions look their attached databases' tables up again. They never do by
	//! themselves. True when they have done so after `since`. Not more than once a second.
	bool ForgetTables(DatabaseInstance &db, Clock::time_point since);
	static constexpr std::chrono::seconds TABLES_LIFETIME = std::chrono::seconds(30);
	bool Any();
	//! Everything that is waiting, for the caller to give back to the pool.
	vector<Kept> TakeAll();
	//! Gives every waiting connection back to its extension's pool.
	void CloseAll(ClientContext &context);

private:
	std::mutex mutex;
	vector<Kept> waiting;
	std::atomic<int> attendants {0};
	std::mutex tables_mutex;
	Clock::time_point tables_forgotten;
};

//! SQLite files that stay open between requests. DuckDB's SQLite extension opens the file for every DuckDB transaction
//! and closes it after, and a handle that was just opened has to read the file's whole schema before its first
//! statement: more work than a short statement itself. So the connection of a file stays in one DuckDB transaction,
//! which keeps the extension's handle open, and after each request's statement the handle is sent COMMIT; BEGIN. That
//! ends SQLite's own transaction, so a write is in the file before the response and no snapshot or lock is held while
//! it waits; the next statement reads the file as it is then. What is left is what the extension expects to find when
//! DuckDB's transaction ends.
//!
//! A file holds a connection, which keeps the database itself alive, so files belong to a server and are closed with
//! it: the server keeps the database alive anyway.
class QuackapiOpenFiles {
public:
	using Clock = std::chrono::steady_clock;
	//! Which file is at a path. Another one may be moved there while this one is open.
	using Identity = std::pair<uint64_t, uint64_t>;
	struct File {
		string database;
		idx_t catalog = 0;
		Identity identity;
		unique_ptr<Connection> connection;
		Clock::time_point opened;
		Clock::time_point given;
	};
	static constexpr idx_t MAX_FILES = 64;
	//! A file that waited this long is closed, so that a detached one does not stay open.
	static constexpr std::chrono::seconds IDLE {5};
	static constexpr std::chrono::seconds LIFETIME {300};

	~QuackapiOpenFiles();
	//! The open file of an attached SQLite database, or a new connection for it. Its `connection` is null when it is
	//! not to be kept: there is no file at the path, as for ':memory:', which the extension opens only once at a time.
	File Take(DatabaseInstance &db, AttachedDatabase &attached, const string &database);
	//! Closes it instead when it is older than LIFETIME or there is no room.
	void Give(File file);
	//! Closes every file that is waiting. A request that is still running closes its own.
	void Close();
	//! Where this server's writers of one file wait for each other. SQLite lets one connection write at a time,
	//! and a connection that finds the file taken sleeps and looks again: a millisecond at first, then longer, while
	//! a short write holds the file for a tenth of that. Eight workers that deleted rows spent most of their time
	//! asleep. A writer that waits here instead goes on the moment the one before it has committed. Another
	//! process still makes SQLite wait its own way.
	shared_ptr<std::timed_mutex> Writers(const Identity &file);

private:
	void CloseIdle();

	std::mutex mutex;
	std::condition_variable wake;
	vector<File> waiting;
	map<Identity, shared_ptr<std::timed_mutex>> writers;
	bool closed = false;
	//! Closes files that waited too long. Started with the first one.
	std::thread closer;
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
//! use_transaction := false. The server is told to stop the statement when the request's time is up, because nothing
//! here can: the extensions wait for its answer whatever happens to the request. The connection is kept for the next
//! request without a reset (QuackapiKeptConnections) unless the statement's text suggests that it changes the session,
//! or quackapi_keep_database_sessions is off.
//!
//! On a connection that was kept, Postgres also keeps the statement's plan. The extension has Postgres parse a
//! statement twice and plan it once for every call. With PREPARE sent once for each connection, what the extension
//! sends from then on is EXECUTE with the values, which is quick to parse and needs no new plan.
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
	//! The statement may change rows. See QuackapiOpenFiles::Writers.
	bool writes = false;
	//! How many connections of `database` may wait in QuackapiKeptConnections: half of what its pool keeps.
	idx_t kept_limit = 0;
	//! The name `sql` is prepared under, or empty when it is not to be prepared. It comes from the text alone: behind
	//! a proxy that shares sessions between clients, a name must never mean another statement.
	string prepared_name;
	//! Set once the statement has succeeded as the extension sends it. EXECUTE takes its values as text and is less
	//! strict about their types, so without this a handler could work on some connections and fail on others.
	mutable std::atomic<bool> proven {false};
	//! How often Postgres refused to prepare the statement or no longer knew it. After a few, it is not tried again.
	mutable std::atomic<uint32_t> refusals {0};

	//! The call `statement` consists of, or nullptr when it has any other shape, or when the attached pool has a
	//! hard connection limit, which only DuckDB's transaction manager waits for.
	static shared_ptr<const QuackapiPostgresCall> TryCreate(Connection &con, const SQLStatement &statement);

	//! Run it. Returns nullptr when it stopped before Postgres executed the statement, for whatever reason: the
	//! caller then plans the handler as usual, which reports the error or, after Postgres dropped an idle
	//! connection, succeeds on a new one.
	//! `kept` is where the connection may wait for the next request, or nullptr to reset it after this one.
	unique_ptr<QueryResult> TryExecute(Connection &con, const identifier_map_t<BoundParameterData> &values,
	                                   QuackapiKeptConnections *kept = nullptr,
	                                   QuackapiOpenFiles *files = nullptr) const;
};

} // namespace duckdb
