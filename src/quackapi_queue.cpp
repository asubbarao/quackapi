#include "quackapi_queue.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// SQL helpers
//===--------------------------------------------------------------------===//

void CheckQuery(unique_ptr<QueryResult> &res, const string &ctx) {
	if (res->HasError()) {
		throw InvalidInputException("quackapi queue %s: %s", ctx, res->GetError());
	}
}

void RunSQL(Connection &con, const string &sql, const string &ctx) {
	auto res = con.Query(sql);
	CheckQuery(res, ctx);
}

} // namespace

void EnsureQuackapiJobsTable(DatabaseInstance &db) {
	QuackapiCheckConnection check(db);
	auto &con = *check;
	// One statement per Query — DuckDB does not accept multi-statement strings here.
	RunSQL(con, "CREATE SEQUENCE IF NOT EXISTS quackapi_job_seq START 1", "create sequence");
	// payload is VARCHAR holding JSON text — avoids a hard runtime dep on LOAD
	// json while still accepting payload::JSON at the function boundary (cast to
	// text on insert). Users can CAST(payload AS JSON) when the json extension
	// is loaded.
	RunSQL(con,
	       "CREATE TABLE IF NOT EXISTS quackapi_jobs ("
	       "id BIGINT PRIMARY KEY, "
	       "queue VARCHAR NOT NULL, "
	       "payload VARCHAR NOT NULL, "
	       "status VARCHAR NOT NULL DEFAULT 'pending', "
	       "attempts INTEGER NOT NULL DEFAULT 0, "
	       "max_attempts INTEGER NOT NULL DEFAULT 3, "
	       "visible_at TIMESTAMP NOT NULL, "
	       "created_at TIMESTAMP NOT NULL, "
	       "updated_at TIMESTAMP NOT NULL, "
	       "last_error VARCHAR, "
	       "delivery_generation BIGINT NOT NULL DEFAULT 0, "
	       "worker_id VARCHAR, "
	       "priority INTEGER DEFAULT 0"
	       ")",
	       "create table");
	// Existing durable queue tables predate delivery fencing. The generation is
	// intentionally persisted with the job: a process restart must not make a
	// stale worker's completion valid again.
	RunSQL(con,
	       "ALTER TABLE quackapi_jobs "
	       // DuckDB cannot ADD COLUMN with a NOT NULL constraint. New tables use
	       // the constraint above; old durable tables are safely backfilled here.
	       "ADD COLUMN IF NOT EXISTS delivery_generation BIGINT DEFAULT 0",
	       "migrate delivery generation");
	RunSQL(con, "UPDATE quackapi_jobs SET delivery_generation = 0 WHERE delivery_generation IS NULL",
	       "backfill delivery generation");
	RunSQL(con, "ALTER TABLE quackapi_jobs ADD COLUMN IF NOT EXISTS priority INTEGER DEFAULT 0", "add priority");
	RunSQL(con,
	       "CREATE INDEX IF NOT EXISTS idx_quackapi_jobs_ready "
	       "ON quackapi_jobs (queue, status, visible_at, id)",
	       "create index");
}

namespace {

//===--------------------------------------------------------------------===//
// CREATE / DROP QUEUE
//===--------------------------------------------------------------------===//

struct QueueStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_queue";

	bool drop = false;
	bool or_replace = false;
	QuackapiQueue queue;

	string ToString() const {
		return (drop ? "DROP QUEUE " : "CREATE QUEUE ") + queue.name;
	}
	string Apply(ClientContext &context);
};

//! visibility_timeout: 30 | '30' | '30s' | '5m' | '1h'
string ParseVisibilityTimeout(const string &value, int32_t &seconds) {
	static const QuackapiDurationRule RULE {"duration", "duration must be non-negative", false, 86400LL * 365};
	int64_t milliseconds = 0;
	string error;
	if (!QuackapiParseDuration(value, RULE, milliseconds, error)) {
		return "visibility_timeout: " + error;
	}
	if (milliseconds > 86400LL * 7 * 1000) {
		return "visibility_timeout: visibility_timeout max is 7 days";
	}
	if (milliseconds < 1000) {
		return "visibility_timeout must be at least 1 second";
	}
	seconds = static_cast<int32_t>(milliseconds / 1000);
	return string();
}

string ApplyQueueOption(QuackapiQueue &queue, const string &key, const string &value) {
	if (key == "max_attempts") {
		const bool valid = QuackapiParseWholeNumber(value, queue.max_attempts);
		return !valid || queue.max_attempts < 1 || queue.max_attempts > 1000 ? "max_attempts must be between 1 and 1000"
		                                                                     : string();
	}
	if (key == "visibility_timeout" || key == "visibility_timeout_sec") {
		return ParseVisibilityTimeout(value, queue.visibility_timeout_sec);
	}
	if (key == "backoff_base_seconds" || key == "backoff_base") {
		const bool valid = QuackapiParseWholeNumber(value, queue.backoff_base_sec);
		return !valid || queue.backoff_base_sec < 0 || queue.backoff_base_sec > 3600
		           ? "backoff_base_seconds must be between 0 and 3600"
		           : string();
	}
	if (key == "keep") {
		static const QuackapiDurationRule RULE {"duration", "keep must be at least 1 second", false, 86400LL * 365};
		int64_t milliseconds = 0;
		string error;
		if (!QuackapiParseDuration(value, RULE, milliseconds, error)) {
			return "keep: " + error;
		}
		queue.keep_sec = milliseconds / 1000;
		return queue.keep_sec < 1 ? "keep must be at least 1 second" : string();
	}
	return "Unknown QUEUE option \"" + key +
	       "\" — expected max_attempts, visibility_timeout, backoff_base_seconds, keep";
}

//! Grammar:
//!   CREATE [OR REPLACE] QUEUE <name>
//!     [WITH ( max_attempts=<n> , visibility_timeout='30s'|30 , backoff_base_seconds=<n> ,
//!            keep='168h' )]
//!   DROP QUEUE <name>
ParserExtensionParseResult QueueDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	QueueStatement statement;
	auto &queue = statement.queue;
	if (QuackapiConsumePrefix(rest, "DROP QUEUE")) {
		auto error = QuackapiConsumeLastName(rest, "DROP QUEUE", queue.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
		return QuackapiStatement<QueueStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "QUEUE", statement.or_replace)) {
		return ParserExtensionParseResult();
	}
	auto name_error = QuackapiConsumeName(rest, "CREATE QUEUE", queue.name);
	if (!name_error.empty()) {
		return ParserExtensionParseResult(name_error);
	}
	if (!QuackapiIsDashedName(queue.name)) {
		return ParserExtensionParseResult("Queue name must be an identifier ([A-Za-z0-9_-]+)");
	}
	if (QuackapiConsumeKeyword(rest, "WITH")) {
		auto error = QuackapiConsumeOptions(
		    rest, [&](const string &key, const string &value) { return ApplyQueueOption(queue, key, value); });
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after WITH options");
		}
	}
	if (!rest.empty()) {
		return ParserExtensionParseResult("Expected WITH (...) after queue name, or end of statement");
	}
	return QuackapiStatement<QueueStatement>::Parsed(std::move(statement));
}

string QueueStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropQueue(queue.name)) {
			throw InvalidInputException("Queue \"%s\" does not exist", queue.name);
		}
		return StringUtil::Format("Dropped queue %s", queue.name);
	}
	// Durable jobs table lives in the user's catalog / .db file.
	EnsureQuackapiJobsTable(*context.db);
	state.AddQueue(queue, or_replace);
	return StringUtil::Format("Queue %s: max_attempts=%d visibility_timeout=%ds", queue.name, queue.max_attempts,
	                          queue.visibility_timeout_sec);
}

//===--------------------------------------------------------------------===//
// Lookup helper
//===--------------------------------------------------------------------===//

//! Its name is the one it was created with, which is how its jobs are stored.
QuackapiQueue RequireQueue(DatabaseInstance &db, const string &name) {
	QuackapiQueue q;
	if (!QuackapiState::Get(db).GetQueue(name, q)) {
		throw InvalidInputException("Queue \"%s\" does not exist — CREATE QUEUE first", name);
	}
	return q;
}

QuackapiQueue RequireQueue(DatabaseInstance &db, const Value &name) {
	return RequireQueue(db, StringValue::Get(name));
}

//===--------------------------------------------------------------------===//
// quackapi_enqueue(queue, payload [, max_attempts [, priority]]) → job_id BIGINT
//===--------------------------------------------------------------------===//

int64_t InsertJob(Connection &con, const string &queue_name, const string &payload_json, int32_t max_att,
                  int32_t priority) {
	// Store payload as JSON text (VARCHAR). Callers may pass JSON or VARCHAR.
	const auto shared = QuackapiSharedPrefix(con);
	string sql =
	    StringUtil::Format("INSERT INTO %squackapi_jobs "
	                       "(id, queue, payload, status, attempts, max_attempts, priority, visible_at, created_at, "
	                       "updated_at) "
	                       "SELECT nextval(%s), %s, %s, 'pending', 0, %d, %d, " QUACKAPI_UTC_NOW ", " QUACKAPI_UTC_NOW
	                       ", " QUACKAPI_UTC_NOW " "
	                       "RETURNING id",
	                       shared, QuackapiQuoteLiteral(shared + "quackapi_job_seq"), QuackapiQuoteLiteral(queue_name),
	                       QuackapiQuoteLiteral(payload_json), max_att, priority);
	auto res = con.Query(sql);
	CheckQuery(res, "enqueue");
	if (res->RowCount() == 0) {
		throw InternalException("quackapi_enqueue: INSERT RETURNING produced no row");
	}
	return res->Collection().GetValue(0, 0).GetValue<int64_t>();
}

int64_t EnqueueJob(DatabaseInstance &db, const string &queue_name, const string &payload_json,
                   int32_t max_attempts_override, int32_t priority) {
	auto q = RequireQueue(db, queue_name);
	int32_t max_att = max_attempts_override > 0 ? max_attempts_override : q.max_attempts;
	if (max_att < 1) {
		throw InvalidInputException("quackapi_enqueue: max_attempts must be >= 1");
	}
	Connection con(db);
	return InsertJob(con, q.name, payload_json, max_att, priority);
}

//===--------------------------------------------------------------------===//
// quackapi_dequeue(queue [, n]) table function — claim jobs
//===--------------------------------------------------------------------===//

//! Recover every expired delivery in a queue. This deliberately does not use
//! a queue-wide "live lease" gate: one active job must never delay recovery of
//! another job whose lease already expired.
void RecoverExpiredJobs(Connection &con, const string &queue_name) {
	const auto others = QuackapiState::Get(*con.context->db).HeldJobs().Others();
	// A legacy database can contain an exhausted pending row from the old expiry
	// path. Dead-letter it before claiming so an upgrade cannot create attempt
	// max_attempts + 1.
	string exhausted_pending_sql =
	    StringUtil::Format("UPDATE quackapi_jobs SET status = 'dead', visible_at = " QUACKAPI_UTC_NOW ", "
	                       "updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL, "
	                       "last_error = COALESCE(last_error, 'attempt limit reached before delivery') "
	                       "WHERE queue = %s AND status = 'pending' AND attempts >= max_attempts",
	                       QuackapiQuoteLiteral(queue_name));
	auto exhausted_pending = con.Query(exhausted_pending_sql);
	CheckQuery(exhausted_pending, "dequeue exhausted-pending sweep");

	// A timed-out final delivery is terminal. Other timed-out deliveries become
	// pending atomically with the state transition and can be claimed below.
	string exhausted_running_sql =
	    StringUtil::Format("UPDATE quackapi_jobs SET status = 'dead', visible_at = " QUACKAPI_UTC_NOW ", "
	                       "updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL, "
	                       "last_error = 'visibility lease expired after maximum attempts' "
	                       "WHERE queue = %s AND status = 'running' "
	                       "AND visible_at <= " QUACKAPI_UTC_NOW " AND attempts >= max_attempts AND %s",
	                       QuackapiQuoteLiteral(queue_name), others);
	auto exhausted_running = con.Query(exhausted_running_sql);
	CheckQuery(exhausted_running, "dequeue exhausted-running sweep");

	string retry_sql =
	    StringUtil::Format("UPDATE quackapi_jobs SET status = 'pending', visible_at = " QUACKAPI_UTC_NOW ", "
	                       "updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL "
	                       "WHERE queue = %s AND status = 'running' "
	                       "AND visible_at <= " QUACKAPI_UTC_NOW " AND attempts < max_attempts AND %s",
	                       QuackapiQuoteLiteral(queue_name), others);
	auto retry = con.Query(retry_sql);
	CheckQuery(retry, "dequeue expiry sweep");
}

//! `condition` narrows the claim: SQL over the columns of quackapi_jobs.
unique_ptr<QueryResult> ClaimPendingJobs(Connection &con, const string &queue_name, int32_t visibility_timeout_sec,
                                         int32_t count, const string &condition = "true") {
	string sql =
	    StringUtil::Format("UPDATE quackapi_jobs SET "
	                       "status = 'running', "
	                       "attempts = attempts + 1, "
	                       "delivery_generation = delivery_generation + 1, "
	                       "visible_at = " QUACKAPI_UTC_NOW " + to_seconds(%d), "
	                       "updated_at = " QUACKAPI_UTC_NOW ", "
	                       "worker_id = NULL "
	                       "WHERE id IN ("
	                       "  SELECT id FROM quackapi_jobs "
	                       "  WHERE queue = %s "
	                       "    AND status = 'pending' "
	                       "    AND attempts < max_attempts "
	                       "    AND " QUACKAPI_JOB_DUE " "
	                       "    AND (%s) "
	                       "  ORDER BY priority DESC NULLS LAST, id LIMIT %d"
	                       ") "
	                       "AND status = 'pending' "
	                       "RETURNING id, queue, payload, status, attempts, max_attempts, visible_at, last_error, "
	                       "delivery_generation, coalesce(priority, 0)",
	                       visibility_timeout_sec, QuackapiQuoteLiteral(queue_name), condition, count);
	unique_ptr<QueryResult> res;
	for (int attempt = 0; attempt < 8; attempt++) {
		res = con.Query(sql);
		if (!res->HasError()) {
			return res;
		}
		const string &err = res->GetError();
		// Concurrent claim on the same tuple — retry; do not surface 422 Conflict.
		if (StringUtil::Contains(err, "Conflict")) {
			continue;
		}
		CheckQuery(res, "dequeue");
	}
	CheckQuery(res, "dequeue");
	return res;
}

//! Claim up to n jobs; one entry per job with the values of its columns.
vector<vector<Value>> DequeueJobs(ClientContext &context, const vector<Value> &arguments) {
	auto queue_name = arguments[0].GetValue<string>();
	int32_t n = arguments.size() > 1 && !arguments[1].IsNull() ? arguments[1].GetValue<int32_t>() : 1;
	if (n < 1) {
		throw InvalidInputException("quackapi_dequeue: n must be >= 1");
	}
	if (n > 1000) {
		throw InvalidInputException("quackapi_dequeue: n max is 1000");
	}
	auto q = RequireQueue(*context.db, queue_name);

	// The gate lives on QuackapiState (one per DatabaseInstance) so static and
	// loadable extension copies serialize claims, expiry recovery, and delivery
	// transitions through the same mutex.
	std::lock_guard<std::mutex> claim_lock(QuackapiState::Get(*context.db).DequeueClaimMutex());

	Connection con(*context.db);
	RecoverExpiredJobs(con, q.name);
	auto res = ClaimPendingJobs(con, q.name, q.visibility_timeout_sec, n);
	vector<vector<Value>> jobs;
	for (idx_t row = 0; row < res->RowCount(); row++) {
		vector<Value> job;
		for (idx_t column = 0; column < res->ColumnCount(); column++) {
			job.push_back(res->Collection().GetValue(column, row));
		}
		jobs.push_back(std::move(job));
	}
	// Not a column of the function: only for the order.
	static constexpr idx_t PRIORITY = 9;
	std::sort(jobs.begin(), jobs.end(), [](const vector<Value> &a, const vector<Value> &b) {
		const auto left = a[PRIORITY].GetValue<int32_t>();
		const auto right = b[PRIORITY].GetValue<int32_t>();
		return left != right ? left > right : a[0].GetValue<int64_t>() < b[0].GetValue<int64_t>();
	});
	return jobs;
}

TableFunction DequeueFunction(vector<LogicalType> arguments) {
	return QuackapiListing<vector<Value>>::Function("quackapi_dequeue", std::move(arguments),
	                                                {{"id", LogicalType::BIGINT},
	                                                 {"queue", LogicalType::VARCHAR},
	                                                 {"payload", LogicalType::VARCHAR},
	                                                 {"status", LogicalType::VARCHAR},
	                                                 {"attempts", LogicalType::INTEGER},
	                                                 {"max_attempts", LogicalType::INTEGER},
	                                                 {"visible_at", LogicalType::TIMESTAMP},
	                                                 {"last_error", LogicalType::VARCHAR},
	                                                 {"delivery_generation", LogicalType::BIGINT}},
	                                                DequeueJobs, [](const vector<Value> &job) { return job; });
}

//===--------------------------------------------------------------------===//
// quackapi_ack(queue, job_id, delivery_generation) → BOOLEAN
//===--------------------------------------------------------------------===//

//! Until when a worker holds the job it claimed.
enum class HoldsUntil : uint8_t {
	//! The end of its lease, as the SQL functions promise.
	LEASE_ENDS,
	//! Somebody else takes the job. For quackapi's own workers: after the machine slept or its clock was set, their
	//! lease has run out, but as long as nobody noticed there is no reason to do the work twice.
	TAKEN_OVER
};

//! The delivery is still this worker's: not finished and not claimed again.
string HeldDelivery(const string &queue_name, int64_t job_id, int64_t delivery_generation, HoldsUntil until) {
	return StringUtil::Format("WHERE id = %lld AND queue = %s AND status = 'running' AND delivery_generation = %lld%s ",
	                          static_cast<long long>(job_id), QuackapiQuoteLiteral(queue_name),
	                          static_cast<long long>(delivery_generation),
	                          until == HoldsUntil::LEASE_ENDS ? " AND visible_at > " QUACKAPI_UTC_NOW : "");
}

//! Runs `sql`, an UPDATE ... RETURNING of one held delivery, and `also` in one transaction. False, and nothing
//! changed, when the delivery is no longer held. The caller has the claim mutex.
bool ChangeDelivery(Connection &con, const string &sql, const string &what,
                    const quackapi_delivery_step_t &also = nullptr) {
	if (also) {
		con.BeginTransaction();
	}
	auto res = con.Query(sql);
	CheckQuery(res, what);
	const bool held = res->RowCount() > 0;
	if (also) {
		if (held) {
			also(con);
		}
		con.Commit();
	}
	return held;
}

bool AckJob(DatabaseInstance &db, const string &queue_name, int64_t job_id, int64_t delivery_generation,
            HoldsUntil until = HoldsUntil::LEASE_ENDS, const quackapi_delivery_step_t &also = nullptr) {
	std::lock_guard<std::mutex> lock(QuackapiState::Get(db).DequeueClaimMutex());
	Connection con(db);
	return ChangeDelivery(con,
	                      "UPDATE quackapi_jobs SET status = 'done', updated_at = " QUACKAPI_UTC_NOW
	                      ", worker_id = NULL " +
	                          HeldDelivery(queue_name, job_id, delivery_generation, until) + "RETURNING id",
	                      "ack", also);
}

//===--------------------------------------------------------------------===//
// quackapi_nack(queue, job_id, delivery_generation [, requeue [, error]]) → VARCHAR status
//===--------------------------------------------------------------------===//

//! `also` runs only when the job is dead. A negative `delay_sec` uses the queue's backoff.
string NackJob(DatabaseInstance &db, const QuackapiQueue &q, int64_t job_id, int64_t delivery_generation, bool requeue,
               const string &error, HoldsUntil until = HoldsUntil::LEASE_ENDS, int32_t delay_sec = -1,
               const quackapi_delivery_step_t &also = nullptr) {
	auto &qa = QuackapiState::Get(db);
	std::lock_guard<std::mutex> lock(qa.DequeueClaimMutex());

	// The shared delivery lock keeps this read and conditional transition one
	// queue operation. The generation + unexpired-lease predicate is repeated in
	// the UPDATE so the ownership proof remains explicit in the SQL itself.
	const auto held = HeldDelivery(q.name, job_id, delivery_generation, until);
	Connection con(db);
	auto read = con.Query("SELECT attempts, max_attempts FROM quackapi_jobs " + held);
	CheckQuery(read, "nack read");
	if (read->RowCount() == 0) {
		return "stale";
	}
	int32_t attempts = read->Collection().GetValue(0, 0).GetValue<int32_t>();
	int32_t max_att = read->Collection().GetValue(1, 0).GetValue<int32_t>();

	const bool to_dead = !requeue || attempts >= max_att;
	int32_t backoff = MaxValue<int32_t>(0, delay_sec);
	if (!to_dead && delay_sec < 0 && q.backoff_base_sec > 0) {
		// exponential: base^min(attempts, 6). backoff_base_sec=0 means immediate retry.
		int exp = MaxValue(0, MinValue(attempts, 6));
		backoff = static_cast<int32_t>(MinValue(std::pow(static_cast<double>(q.backoff_base_sec), exp), 3600.0));
	}
	const string status = to_dead ? "dead" : "pending";
	auto sql = StringUtil::Format("UPDATE quackapi_jobs SET status = '%s', "
	                              "visible_at = " QUACKAPI_UTC_NOW " + to_seconds(%d), "
	                              "last_error = %s, updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL ",
	                              status, to_dead ? 0 : backoff, QuackapiQuoteLiteral(error.empty() ? "nack" : error)) +
	           held + "RETURNING id";
	return ChangeDelivery(con, sql, "nack", to_dead ? also : nullptr) ? status : "stale";
}

//===--------------------------------------------------------------------===//
// quackapi_renew(queue, job_id, delivery_generation) → BOOLEAN
//===--------------------------------------------------------------------===//

bool RenewJob(DatabaseInstance &db, const QuackapiQueue &q, int64_t job_id, int64_t delivery_generation,
              HoldsUntil until = HoldsUntil::LEASE_ENDS) {
	std::lock_guard<std::mutex> lock(QuackapiState::Get(db).DequeueClaimMutex());
	Connection con(db);
	return ChangeDelivery(con,
	                      StringUtil::Format("UPDATE quackapi_jobs SET visible_at = " QUACKAPI_UTC_NOW
	                                         " + to_seconds(%d), "
	                                         "updated_at = " QUACKAPI_UTC_NOW " ",
	                                         q.visibility_timeout_sec) +
	                          HeldDelivery(q.name, job_id, delivery_generation, until) + "RETURNING id",
	                      "renew");
}

//===--------------------------------------------------------------------===//
// Scalar functions over those calls
//===--------------------------------------------------------------------===//

//! One queue call per row. A NULL among the first `required` arguments gives NULL without a call.
void CallPerRow(DataChunk &args, ExpressionState &state, Vector &result, idx_t required,
                Value (*call)(DatabaseInstance &db, const vector<Value> &arguments)) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().InterruptCheck();
		vector<Value> arguments;
		bool missing = false;
		for (idx_t column = 0; column < args.ColumnCount(); column++) {
			arguments.push_back(args.data[column].GetValue(row));
			missing = missing || (column < required && arguments.back().IsNull());
		}
		result.SetValue(row, missing ? Value(result.GetType()) : call(db, arguments));
	}
}

//! enqueue(queue, payload [, max_attempts [, priority]])
void EnqueueScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	CallPerRow(args, state, result, 2, [](DatabaseInstance &db, const vector<Value> &a) {
		auto max_attempts = a.size() > 2 && !a[2].IsNull() ? a[2].GetValue<int32_t>() : 0;
		auto priority = a.size() > 3 && !a[3].IsNull() ? a[3].GetValue<int32_t>() : 0;
		return Value::BIGINT(EnqueueJob(db, StringValue::Get(a[0]), StringValue::Get(a[1]), max_attempts, priority));
	});
}

//! ack(queue, job_id, delivery_generation)
void AckScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	CallPerRow(args, state, result, 3, [](DatabaseInstance &db, const vector<Value> &a) {
		auto queue = RequireQueue(db, a[0]);
		return Value::BOOLEAN(AckJob(db, queue.name, a[1].GetValue<int64_t>(), a[2].GetValue<int64_t>()));
	});
}

//! nack(queue, job_id, delivery_generation [, requeue [, error]])
void NackScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	CallPerRow(args, state, result, 3, [](DatabaseInstance &db, const vector<Value> &a) {
		auto requeue = a.size() <= 3 || a[3].IsNull() || a[3].GetValue<bool>();
		auto error = a.size() > 4 && !a[4].IsNull() ? StringValue::Get(a[4]) : string("nack");
		auto queue = RequireQueue(db, a[0]);
		return Value(NackJob(db, queue, a[1].GetValue<int64_t>(), a[2].GetValue<int64_t>(), requeue, error));
	});
}

//! renew(queue, job_id, delivery_generation)
void RenewScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	CallPerRow(args, state, result, 3, [](DatabaseInstance &db, const vector<Value> &a) {
		auto queue = RequireQueue(db, a[0]);
		return Value::BOOLEAN(RenewJob(db, queue, a[1].GetValue<int64_t>(), a[2].GetValue<int64_t>()));
	});
}

//===--------------------------------------------------------------------===//
// quackapi_queues() — name, depth, in_flight, dead (+ options)
//===--------------------------------------------------------------------===//

struct QueueEntry {
	QuackapiQueue queue;
	int64_t depth = 0;
	int64_t in_flight = 0;
	int64_t dead = 0;
};

vector<QueueEntry> SnapshotQueueEntries(ClientContext &context, const vector<Value> &) {
	vector<QueueEntry> entries;
	for (auto &queue : QuackapiState::Get(*context.db).SnapshotQueues()) {
		QueueEntry entry;
		entry.queue = queue;
		entries.push_back(std::move(entry));
	}

	// Jobs table may not exist yet if no CREATE QUEUE ran (empty registry).
	if (entries.empty()) {
		return entries;
	}
	Connection con(*context.db);
	// depth = claimable (pending OR running with expired lease)
	// in_flight = running with active lease
	// dead = dead
	auto res = con.Query("SELECT queue, "
	                     "count(*) FILTER (WHERE status = 'pending' OR "
	                     "  (status = 'running' AND visible_at <= " QUACKAPI_UTC_NOW "))::BIGINT AS depth, "
	                     "count(*) FILTER (WHERE status = 'running' AND visible_at > " QUACKAPI_UTC_NOW
	                     ")::BIGINT AS in_flight, "
	                     "count(*) FILTER (WHERE status = 'dead')::BIGINT AS dead "
	                     "FROM quackapi_jobs GROUP BY queue");
	if (res->HasError()) {
		return entries;
	}
	// Jobs of a dropped queue match no entry and are left out.
	for (idx_t row = 0; row < res->RowCount(); row++) {
		auto name = res->Collection().GetValue(0, row).GetValue<string>();
		for (auto &entry : entries) {
			if (entry.queue.name == name) {
				entry.depth = res->Collection().GetValue(1, row).GetValue<int64_t>();
				entry.in_flight = res->Collection().GetValue(2, row).GetValue<int64_t>();
				entry.dead = res->Collection().GetValue(3, row).GetValue<int64_t>();
			}
		}
	}
	return entries;
}

} // namespace

//===--------------------------------------------------------------------===//
// The same calls for quackapi's own workers
//===--------------------------------------------------------------------===//

std::shared_ptr<void> QuackapiHeldJobs::Hold(int64_t job_id) {
	{
		std::lock_guard<std::mutex> guard(mutex);
		ids.insert(job_id);
	}
	auto self = shared_from_this();
	return std::shared_ptr<void>(nullptr, [self, job_id](void *) {
		std::lock_guard<std::mutex> guard(self->mutex);
		self->ids.erase(job_id);
	});
}

string QuackapiHeldJobs::Others() {
	std::lock_guard<std::mutex> guard(mutex);
	if (ids.empty()) {
		return "true";
	}
	string list;
	for (auto id : ids) {
		list += (list.empty() ? "" : ", ") + std::to_string(id);
	}
	return "id NOT IN (" + list + ")";
}

string QuackapiJobsToClaim(DatabaseInstance &db) {
	return "((status = 'pending' AND " QUACKAPI_JOB_DUE ") OR (status = 'running' AND visible_at <= " QUACKAPI_UTC_NOW
	       " AND " +
	       QuackapiState::Get(db).HeldJobs().Others() + "))";
}

void QuackapiEnsureQueue(DatabaseInstance &db, const QuackapiQueue &defaults) {
	EnsureQuackapiJobsTable(db);
	auto &state = QuackapiState::Get(db);
	QuackapiQueue existing;
	if (!state.GetQueue(defaults.name, existing)) {
		state.AddQueue(defaults, true);
	}
}

void QuackapiUpgradeJobsTable(DatabaseInstance &db) {
	Connection con(db);
	auto table = con.TableInfo("quackapi_jobs");
	if (table && std::none_of(table->columns.begin(), table->columns.end(), [](const ColumnDefinition &column) {
		    return column.GetName() == Identifier("priority");
	    })) {
		EnsureQuackapiJobsTable(db);
	}
}

int64_t QuackapiInsertJob(Connection &con, const QuackapiQueue &queue, const string &payload, int32_t priority) {
	return InsertJob(con, queue.name, payload, queue.max_attempts, priority);
}

bool QuackapiCancelJob(DatabaseInstance &db, int64_t job_id, const string &error,
                       const quackapi_delivery_step_t &also) {
	std::lock_guard<std::mutex> lock(QuackapiState::Get(db).DequeueClaimMutex());
	Connection con(db);
	return ChangeDelivery(con,
	                      "UPDATE quackapi_jobs SET status = 'dead', visible_at = " QUACKAPI_UTC_NOW
	                      ", updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL, last_error = " +
	                          QuackapiQuoteLiteral(error) + " WHERE id = " + std::to_string(job_id) +
	                          " AND status IN ('pending', 'running') RETURNING id",
	                      "cancel", also);
}

bool QuackapiClaimJob(DatabaseInstance &db, const QuackapiQueue &queue, const string &condition,
                      QuackapiDelivery &delivery) {
	Connection con(db);
	// Most polls find nothing: look before taking the lock and writing.
	auto due = con.Query("SELECT 1 FROM quackapi_jobs WHERE queue = " + QuackapiQuoteLiteral(queue.name) + " AND " +
	                     QuackapiJobsToClaim(db) + " LIMIT 1");
	CheckQuery(due, "poll");
	if (due->RowCount() == 0) {
		return false;
	}
	std::lock_guard<std::mutex> claim_lock(QuackapiState::Get(db).DequeueClaimMutex());
	RecoverExpiredJobs(con, queue.name);
	auto res = ClaimPendingJobs(con, queue.name, queue.visibility_timeout_sec, 1, condition);
	if (res->RowCount() == 0) {
		return false;
	}
	delivery.queue = queue;
	delivery.job_id = res->Collection().GetValue(0, 0).GetValue<int64_t>();
	delivery.payload = res->Collection().GetValue(2, 0).GetValue<string>();
	delivery.generation = res->Collection().GetValue(8, 0).GetValue<int64_t>();
	delivery.attempt = res->Collection().GetValue(4, 0).GetValue<int32_t>();
	delivery.max_attempts = res->Collection().GetValue(5, 0).GetValue<int32_t>();
	delivery.held = QuackapiState::Get(db).HeldJobs().Hold(delivery.job_id);
	return true;
}

bool QuackapiFinishJob(DatabaseInstance &db, const QuackapiDelivery &delivery, const quackapi_delivery_step_t &also) {
	return AckJob(db, delivery.queue.name, delivery.job_id, delivery.generation, HoldsUntil::TAKEN_OVER, also);
}

string QuackapiFailJob(DatabaseInstance &db, const QuackapiDelivery &delivery, bool retry, const string &error,
                       int32_t delay_sec, const quackapi_delivery_step_t &when_dead) {
	return NackJob(db, delivery.queue, delivery.job_id, delivery.generation, retry, error, HoldsUntil::TAKEN_OVER,
	               delay_sec, when_dead);
}

string QuackapiReturnJob(DatabaseInstance &db, const QuackapiDelivery &delivery) {
	std::lock_guard<std::mutex> lock(QuackapiState::Get(db).DequeueClaimMutex());
	Connection con(db);
	const bool held = ChangeDelivery(
	    con,
	    "UPDATE quackapi_jobs SET status = 'pending', attempts = attempts - 1, visible_at = " QUACKAPI_UTC_NOW
	    ", updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL " +
	        HeldDelivery(delivery.queue.name, delivery.job_id, delivery.generation, HoldsUntil::TAKEN_OVER) +
	        "RETURNING id",
	    "return");
	return held ? "pending" : "stale";
}

idx_t QuackapiPurgeQueue(Connection &con, const string &queue, int64_t keep_sec, idx_t limit, const string &condition) {
	auto result = con.Query(StringUtil::Format(
	    "DELETE FROM quackapi_jobs WHERE id IN (SELECT id FROM quackapi_jobs WHERE queue = %s "
	    "AND status IN ('done', 'dead') AND (%s) AND updated_at <= " QUACKAPI_UTC_NOW " - to_seconds(%lld) LIMIT %llu) "
	    "RETURNING 1",
	    QuackapiQuoteLiteral(queue), condition, static_cast<long long>(keep_sec),
	    static_cast<unsigned long long>(limit)));
	CheckQuery(result, "purge");
	return result->RowCount();
}

bool QuackapiRenewJob(DatabaseInstance &db, const QuackapiDelivery &delivery) {
	return RenewJob(db, delivery.queue, delivery.job_id, delivery.generation, HoldsUntil::TAKEN_OVER);
}

//===--------------------------------------------------------------------===//
// Public registration
//===--------------------------------------------------------------------===//

void QuackapiWritesElsewhere(ClientContext &, FunctionModifiedDatabasesInput &input) {
	for (auto &entry : input.properties.modified_databases) {
		if (entry.second.modifications.DeleteData()) {
			entry.second.modifications |= DatabaseModificationType::SEQUENCE;
		}
	}
}

ParserExtension QueueDdlParserExtension() {
	return QuackapiStatement<QueueStatement>::Extension<QueueDdlParse>();
}

// Mutations must run at execution time, never during planning or constant folding.
static ScalarFunction QueueMutation(ScalarFunction function) {
	function.SetVolatile();
	function.SetModifiedDatabasesCallback(QuackapiWritesElsewhere);
	return function;
}

void RegisterQuackapiQueueFunctions(ExtensionLoader &loader) {
	// enqueue(queue, payload [, max_attempts [, priority]])
	ScalarFunctionSet enqueue_set("quackapi_enqueue");
	for (auto &payload : {LogicalType(LogicalType::VARCHAR), LogicalType::JSON()}) {
		for (idx_t optional = 0; optional <= 2; optional++) {
			vector<LogicalType> arguments {LogicalType::VARCHAR, payload};
			arguments.resize(2 + optional, LogicalType::INTEGER);
			auto enqueue = QueueMutation(
			    ScalarFunction("quackapi_enqueue", std::move(arguments), LogicalType::BIGINT, EnqueueScalar));
			// NULL for max_attempts means the queue's.
			enqueue.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
			enqueue_set.AddFunction(std::move(enqueue));
		}
	}
	RegisterFallible(loader, enqueue_set);

	// dequeue(queue) / dequeue(queue, n)
	TableFunctionSet dequeue_set("quackapi_dequeue");
	dequeue_set.AddFunction(DequeueFunction({LogicalType::VARCHAR}));
	dequeue_set.AddFunction(DequeueFunction({LogicalType::VARCHAR, LogicalType::INTEGER}));
	QuackapiRegister(loader, dequeue_set);

	// Delivery ownership is mandatory. The retired two-argument form could let
	// an expired worker complete a newer delivery of the same job.
	RegisterFallible(loader, QueueMutation(ScalarFunction(
	                             "quackapi_ack", {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT},
	                             LogicalType::BOOLEAN, AckScalar)));

	// nack(queue, job_id, delivery_generation [, requeue [, error]])
	ScalarFunctionSet nack_set("quackapi_nack");
	nack_set.AddFunction(
	    QueueMutation(ScalarFunction("quackapi_nack", {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT},
	                                 LogicalType::VARCHAR, NackScalar)));
	nack_set.AddFunction(QueueMutation(ScalarFunction(
	    "quackapi_nack", {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BOOLEAN},
	    LogicalType::VARCHAR, NackScalar)));
	nack_set.AddFunction(QueueMutation(ScalarFunction(
	    "quackapi_nack",
	    {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BOOLEAN, LogicalType::VARCHAR},
	    LogicalType::VARCHAR, NackScalar)));
	RegisterFallible(loader, nack_set);

	// renew(queue, job_id, delivery_generation) → bool
	RegisterFallible(loader, QueueMutation(ScalarFunction(
	                             "quackapi_renew", {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT},
	                             LogicalType::BOOLEAN, RenewScalar)));

	// queues() inspection
	QuackapiRegister(loader, QuackapiListing<QueueEntry>::Function(
	                             "quackapi_queues", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"depth", LogicalType::BIGINT},
	                              {"in_flight", LogicalType::BIGINT},
	                              {"dead", LogicalType::BIGINT},
	                              {"max_attempts", LogicalType::INTEGER},
	                              {"visibility_timeout_sec", LogicalType::INTEGER},
	                              {"backoff_base_sec", LogicalType::INTEGER}},
	                             SnapshotQueueEntries, [](const QueueEntry &entry) -> vector<Value> {
		                             return {Value(entry.queue.name),
		                                     Value::BIGINT(entry.depth),
		                                     Value::BIGINT(entry.in_flight),
		                                     Value::BIGINT(entry.dead),
		                                     Value::INTEGER(entry.queue.max_attempts),
		                                     Value::INTEGER(entry.queue.visibility_timeout_sec),
		                                     Value::INTEGER(entry.queue.backoff_base_sec)};
	                             }));
}

} // namespace duckdb
