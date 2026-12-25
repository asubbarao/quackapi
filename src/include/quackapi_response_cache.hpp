#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <mutex>
#include <utility>

#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

namespace duckdb {
class Connection;
class DatabaseInstance;
class ExtensionLoader;

//! (database oid, table oid)
using quackapi_table_id_t = std::pair<idx_t, idx_t>;

//! Which attached databases have changed, and when, on a clock that ticks once per writing commit.
//!
//! A commit ticks after its rows became visible and before the writer hears of it. So an answer computed by a
//! request that read the clock before its first query holds no older data than that reading, and a client that
//! saw its write succeed never gets an answer from before it.
class QuackapiChangeClock {
public:
	uint64_t Now() const {
		return now.load();
	}
	void DatabaseChanged(idx_t database);
	//! A commit that is known to have touched one table only.
	void TableChanged(quackapi_table_id_t table);
	//! Whether one of these, or an unknown part of its database, changed after `time`.
	bool ChangedSince(uint64_t time, const vector<quackapi_table_id_t> &tables) const;

private:
	mutable std::mutex mutex;
	std::atomic<uint64_t> now {1};
	unordered_map<idx_t, uint64_t> databases;
	vector<std::pair<quackapi_table_id_t, uint64_t>> tables;
};

//! Whether every change to what a query returns is a commit to a DuckDB table, and to which.
struct QuackapiReadSet {
	//! Every table, view, macro and type it uses.
	vector<quackapi_table_id_t> tables;
	//! False when the types of its parameters are not known, so the rest covers only a part of the query.
	bool complete = false;
	//! Why a change could go unnoticed. Empty: it could not.
	string untracked;

	static QuackapiReadSet Of(Connection &con, const string &sql, const identifier_map_t<BoundParameterData> &values);
};

//! One stored answer, as the handler gave it: before compression and before any header that belongs to a request.
struct QuackapiCachedAnswer {
	string route;
	int status = 200;
	vector<std::pair<string, string>> headers;
	string body;
	string etag;
	timestamp_t created_at;
	std::chrono::steady_clock::time_point created;
	std::chrono::steady_clock::time_point expires = std::chrono::steady_clock::time_point::max();
	//! Set for CACHE without TTL: the answer holds until one of these tables changes.
	bool until_change = false;
	uint64_t clock = 0;
	vector<quackapi_table_id_t> tables;
	mutable std::atomic<uint64_t> hits {0};
};

//! One row of quackapi_cache().
struct QuackapiCacheListing {
	string route;
	int status;
	idx_t bytes;
	uint64_t hits;
	timestamp_t created_at;
	int64_t expires_in_ms;
	string etag;
};

//! Answers of routes with a CACHE clause, by everything that decides them: the SQL after row policies, every bound
//! value and the format. A request gets here only after its own auth, middleware and validation, so an entry can
//! only reach someone for whom the handler would have given the same answer.
class QuackapiResponseCache {
public:
	static constexpr int64_t DEFAULT_MAX_BYTES = 64 * 1024 * 1024;

	QuackapiChangeClock &Clock() {
		return *clock;
	}
	//! From now on, tell the clock about every commit in this database instance.
	void WatchChanges(DatabaseInstance &db);
	//! Commits of this connection only ever write to `table`, so other tables' answers survive them.
	void WatchOneTable(Connection &con, const QualifiedName &table_name);

	//! The stored answer, or null with `claimed` set: the caller computes it and then calls Publish or Abandon.
	//! While another request computes the same answer this waits for it, until `stop` says so; then null, not claimed.
	//! The same when that answer turns out to be one that is not kept: waiting for the next would be in vain, too.
	shared_ptr<const QuackapiCachedAnswer> FindOrClaim(const string &key, const std::function<bool()> &stop,
	                                                   bool &claimed);
	void Publish(const string &key, shared_ptr<const QuackapiCachedAnswer> answer, idx_t max_bytes);
	//! `not_kept`: there was an answer, but not one to keep. Otherwise the next request computes it.
	void Abandon(const string &key, bool not_kept);

	//! Forgets the answers of one route, or all when `route` is empty. Returns how many there were.
	idx_t Clear(const string &route);
	vector<QuackapiCacheListing> Snapshot();

private:
	struct Entry {
		shared_ptr<const QuackapiCachedAnswer> answer;
		idx_t bytes;
		std::list<string>::iterator age;
	};

	bool Holds(const QuackapiCachedAnswer &answer) const;
	void Remove(unordered_map<string, Entry>::iterator entry);

	const shared_ptr<QuackapiChangeClock> clock = make_shared_ptr<QuackapiChangeClock>();
	std::mutex watch_mutex;
	bool watching = false;

	std::mutex mutex;
	std::condition_variable computed;
	unordered_map<string, Entry> entries;
	//! Keys, the longest unused first.
	std::list<string> ages;
	idx_t total_bytes = 0;
	//! An answer that is being computed. The requests that wait for it hold it too.
	struct Computation {
		//! How often the cache had been cleared when it began.
		uint64_t clears;
		//! It gave an answer that is not kept. The next one would most likely not be, either.
		bool not_kept = false;
	};
	//! Call with `mutex` held.
	void Finish(const string &key, bool not_kept);

	unordered_map<string, shared_ptr<Computation>> computing;
	uint64_t clears = 0;
};

//! A weak ETag for a body: compression may change its bytes on the way.
string QuackapiMakeETag(const string &body);
//! True when an If-None-Match header names this ETag.
bool QuackapiETagMatches(const string &if_none_match, const string &etag);

//! quackapi_cache() and quackapi_clear_cache([route])
void RegisterQuackapiCacheFunctions(ExtensionLoader &loader);

} // namespace duckdb
