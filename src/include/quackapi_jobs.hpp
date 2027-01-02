//===----------------------------------------------------------------------===//
// quackapi_jobs.hpp
//
// Work that a request leaves behind: the handlers of ASYNC routes, and webhook messages to send. Both are jobs of
// ordinary queues (quackapi_queue.hpp), and a running server has the threads that claim them.
//
// Delivery is at least once. A job that was running when the process died, or whose lease ran out, runs again.
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "quackapi_auth.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

class Connection;
class DatabaseInstance;
class ExtensionLoader;

//===--------------------------------------------------------------------===//
// Shared by ASYNC and IDEMPOTENT, which both keep an answer and give it back later
//===--------------------------------------------------------------------===//

//! An HTTP answer as it is kept in a table.
struct QuackapiKeptAnswer {
	int status = 0;
	vector<std::pair<string, string>> headers;
	string body;

	//! STRUCT(name VARCHAR, value VARCHAR)[]
	Value HeadersValue() const;
	void ReadHeaders(const Value &value);
};

//! Who sent an authenticated request: the same for every credential of one subject, different for any other caller.
//! Empty for a public route. Never contains the credential itself.
string QuackapiCallerId(DatabaseInstance &db, const string &scheme, const QuackapiAuthResult &auth_result,
                        const case_insensitive_map_t<string> &headers, const QuackapiQueryLookup &query);
//! SHA-256 in hex over the parts and their lengths, so that no two lists give the same text.
string QuackapiHashParts(const vector<string> &parts);
//! `bytes` unpredictable bytes from the operating system, in hex.
string QuackapiSecureRandomHex(idx_t bytes);
string QuackapiHex(const string &raw);

//===--------------------------------------------------------------------===//
// ASYNC routes
//===--------------------------------------------------------------------===//

//! A stored request of an ASYNC route.
struct QuackapiAsyncJob {
	//! "job_" and 32 random hex digits. On a public route, knowing it is what lets a client read the job.
	string id;
	string route;
	string auth_scheme;
	//! QuackapiCallerId() of the client that made it.
	string caller;
	bool authenticated = false;
	//! The caller's own database, for a scheme with TENANT_CLAIM.
	string tenant;
	unordered_map<string, string> claims;
	//! The handler's parameters, checked and cast when the request arrived.
	vector<std::pair<string, Value>> arguments;
	string accept;
	int64_t keep_sec = 86400;
	int32_t priority = 0;
};

//! What GET /jobs/<id> tells.
struct QuackapiAsyncJobStatus {
	string id;
	string route;
	string auth_scheme;
	string caller;
	//! queued, running, done or failed.
	string state;
	int64_t attempts = 0;
	string last_error;
	//! What the handler reported with quackapi_job_progress(); NULL until it does.
	Value progress;
	Value progress_message;
	Value created_at;
	Value finished_at;
	//! status 0 until there is one.
	QuackapiKeptAnswer answer;
};

//! Creates the table and the route's queue. For CREATE ROUTE ... ASYNC.
void QuackapiPrepareAsyncRoute(DatabaseInstance &db, const QuackapiRoute &route);
//! Whether `limit` jobs or more already wait in the queue.
bool QuackapiQueueIsFull(Connection &con, const QuackapiQueue &queue, idx_t limit);
//! Stores the job in the transaction of `con`, and sets its id.
void QuackapiSubmitAsyncJob(Connection &con, const QuackapiQueue &queue, QuackapiAsyncJob &job);
//! Adds the columns that the tables of an earlier version lack, if there are any.
void QuackapiUpgradeJobTables(DatabaseInstance &db);
//! Whether an ASYNC handler gets $<name> from quackapi: $job_id and $job_attempt.
bool QuackapiIsJobParameter(const string &name);
//! "job_" and 32 hex digits.
bool QuackapiIsJobId(const string &id);
//! Ends a job that is waiting or running, for good. False when there is none.
bool QuackapiCancelAsyncJob(DatabaseInstance &db, const string &id);
//! quackapi_async_jobs() and quackapi_job_progress().
void RegisterQuackapiJobFunctions(ExtensionLoader &loader);
//! `path` as /jobs/<id> or /jobs/<id>/result. Looks only at its form.
bool QuackapiParseJobPath(const string &path, string &id, bool &result_only);
bool QuackapiFindAsyncJob(Connection &con, const string &id, QuackapiAsyncJobStatus &job);
//! The JSON body of GET /jobs/<id>. The answer is included when it is JSON and at most `max_answer_bytes` long.
string QuackapiAsyncJobJson(const QuackapiAsyncJobStatus &job, idx_t max_answer_bytes);

//===--------------------------------------------------------------------===//
// The workers
//===--------------------------------------------------------------------===//

//! A claimed job while a worker has it. The keeper thread renews its lease.
class QuackapiJobLease {
public:
	explicit QuackapiJobLease(QuackapiDelivery delivery);

	const QuackapiDelivery delivery;

	//! What stops the work early, called when the lease is lost or the server stops; at once if that has happened.
	//! Pass nullptr before anything the function uses goes away.
	void OnStop(std::function<void()> stop);
	void Stop(bool lease_lost);
	//! As Stop(false), without telling the work: Stop() may have to wait.
	void Mark();
	bool Lost() const;
	//! Stopped, for either reason.
	bool Stopped() const;

private:
	friend class QuackapiJobRunner;
	mutable std::mutex mutex;
	std::function<void()> stop;
	std::atomic<bool> marked {false};
	bool stopped = false;
	bool lost = false;
	std::chrono::steady_clock::time_point next_renewal;
};

//! How one attempt at an ASYNC handler ended.
struct QuackapiAsyncOutcome {
	QuackapiKeptAnswer answer;
	bool failed = false;
	//! Trying again may help.
	bool retry = false;
	string error;
};

//! Creates the table in which queues WITH (run = 'sql') keep every run.
void QuackapiEnsureQueueRunsTable(DatabaseInstance &db);
//! quackapi_queue_runs().
void RegisterQuackapiQueueRunFunctions(ExtensionLoader &loader);

//! The background threads of one server.
class QuackapiJobRunner {
public:
	using run_handler_t =
	    std::function<QuackapiAsyncOutcome(const shared_ptr<DatabaseInstance> &db, const QuackapiRoute &route,
	                                       const QuackapiAsyncJob &job, QuackapiJobLease &lease)>;

	QuackapiJobRunner(DatabaseInstance &db, idx_t async_threads, run_handler_t run_handler);
	~QuackapiJobRunner();
	//! Has running jobs interrupted, which go back to their queue, and does not wait.
	void RequestStop();
	//! The same, and joins the threads.
	void Stop();

private:
	//! Calls `look`, which does what there is to do and answers when to look again, until the server stops. It is
	//! called earlier when there is news of a job, or with `also_when_sql_ends` of a run of RunSqlQueues() that has
	//! ended.
	void Work(const std::function<quackapi_time_t(const shared_ptr<DatabaseInstance> &)> &look,
	          bool also_when_sql_ends = false);
	void KeepLeases();
	//! Renews the leases that are due for it.
	void Renew(const std::vector<std::shared_ptr<QuackapiJobLease>> &held);
	quackapi_time_t RunAsyncJob(const shared_ptr<DatabaseInstance> &db);
	quackapi_time_t SendWebhook(const shared_ptr<DatabaseInstance> &db);
	//! One thread for all queues WITH (run = 'sql'). It gives each job it claims a thread of its own, because these
	//! jobs mostly wait: for another server, a shell command or a lane.
	void RunSqlQueues();
	struct SqlRun {
		std::thread thread;
		std::atomic<bool> ended {false};
	};
	//! Starts what may start now. Returns when a lane allows the next one.
	quackapi_time_t StartSqlJobs(const shared_ptr<DatabaseInstance> &db, std::vector<std::unique_ptr<SqlRun>> &runs);
	//! The queue after which the next look begins, so that queues in one lane take turns.
	string last_sql_queue;
	void RunSqlJob(const shared_ptr<DatabaseInstance> &db, const std::shared_ptr<QuackapiJobLease> &lease,
	               QuackapiLaneTurn &turn);
	static void GiveBack(DatabaseInstance &db, const QuackapiDelivery &delivery, bool started);
	std::shared_ptr<QuackapiJobLease> Hold(QuackapiDelivery delivery);
	//! Claims and holds one job of this queue that meets `condition`. Nothing when there is none.
	std::shared_ptr<QuackapiJobLease> Claim(DatabaseInstance &db, const string &queue_name, const string &condition);
	//! The leases that a worker still has.
	std::vector<std::shared_ptr<QuackapiJobLease>> Held();
	//! Calls `write` until it succeeds. Returns its last error when the lease is lost, or after some time.
	string Conclude(const QuackapiJobLease &lease, const std::function<void()> &write);
	//! Deletes what has been kept long enough.
	void DeleteOld();
	//! Looks after the connections to other databases (QuackapiKeptConnections::Tend).
	struct Tending {
		std::mutex mutex;
		std::condition_variable changed;
		std::atomic<bool> stopping {false};
		bool ended = false;
	};
	static void TendConnections(std::shared_ptr<Tending> tending, weak_ptr<DatabaseInstance> database);
	std::shared_ptr<Tending> tending;

	const weak_ptr<DatabaseInstance> db_ptr;
	const run_handler_t run_handler;
	const std::shared_ptr<QuackapiJobSignal> signal;
	std::atomic<bool> stopping {false};
	std::mutex leases_mutex;
	std::condition_variable leases_changed;
	uint64_t leases_changed_count = 0;
	//! Threads that may still claim a job.
	std::atomic<idx_t> working {0};
	//! A lease ends when its worker lets go of it.
	std::vector<std::weak_ptr<QuackapiJobLease>> leases;
	std::vector<std::thread> threads;
};

} // namespace duckdb
