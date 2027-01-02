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
#include "quackapi_jobs.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"

#include <algorithm>
#include <mutex>
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// SQL helpers
//===--------------------------------------------------------------------===//

unique_ptr<QueryResult> CheckQuery(unique_ptr<QueryResult> res, const string &ctx) {
	if (res->HasError()) {
		throw InvalidInputException("quackapi queue %s: %s", ctx, res->GetError());
	}
	return res;
}

void RunSQL(Connection &con, const string &sql, const string &ctx) {
	CheckQuery(con.Query(sql), ctx);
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
	       "priority INTEGER DEFAULT 0, "
	       "key VARCHAR"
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
	RunSQL(con, "ALTER TABLE quackapi_jobs ADD COLUMN IF NOT EXISTS key VARCHAR", "add key");
	RunSQL(con,
	       "CREATE INDEX IF NOT EXISTS idx_quackapi_jobs_ready "
	       "ON quackapi_jobs (queue, status, visible_at, id)",
	       "create index");
}

namespace {

//===--------------------------------------------------------------------===//
// CREATE / DROP QUEUE
//===--------------------------------------------------------------------===//

//! For a queue WITH (run = 'sql') and without `keep`: it adds a row for every run, by itself.
constexpr int64_t KEEP_SQL_JOBS_SEC = 86400LL * 7;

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
		return QuackapiParseNumber(key, value, 1, 1000, queue.max_attempts);
	}
	if (key == "visibility_timeout" || key == "visibility_timeout_sec") {
		return ParseVisibilityTimeout(value, queue.visibility_timeout_sec);
	}
	if (key == "backoff_base_seconds" || key == "backoff_base") {
		return QuackapiParseNumber("backoff_base_seconds", value, 0, 3600, queue.backoff_base_sec);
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
	if (key == "run") {
		queue.runs_sql = StringUtil::CIEquals(value, "sql");
		return queue.runs_sql ? string() : "run must be 'sql': the server then runs each payload as SQL";
	}
	if (key == "at_once") {
		return QuackapiParseNumber(key, value, 1, 256, queue.at_once);
	}
	if (key == "lane") {
		queue.lane = value;
		return value.empty() ? "lane must be the name of a lane" : string();
	}
	if (key == "timeout") {
		static const QuackapiDurationRule RULE {"duration", "timeout must be positive", true, 86400LL * 31};
		string error;
		return QuackapiParseDuration(value, RULE, queue.timeout_ms, error) ? string() : "timeout: " + error;
	}
	return "Unknown QUEUE option \"" + key +
	       "\" — expected max_attempts, visibility_timeout, backoff_base_seconds, keep, run, at_once, lane, timeout";
}

//! Grammar:
//!   CREATE [OR REPLACE] QUEUE <name>
//!     [WITH ( max_attempts=<n> , visibility_timeout='30s'|30 , backoff_base_seconds=<n> ,
//!            keep='168h' , run='sql' , at_once=<n> , lane=<name> , timeout='1h' )]
//!   DROP QUEUE <name>
ParserExtensionParseResult QueueDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	QueueStatement statement;
	auto &queue = statement.queue;
	string error;
	if (!QuackapiConsumeCreateOrDrop(rest, "QUEUE", statement.drop, statement.or_replace, queue.name, error)) {
		return ParserExtensionParseResult();
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	if (statement.drop) {
		return QuackapiStatement<QueueStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiIsDashedName(queue.name)) {
		return ParserExtensionParseResult("Queue name must be an identifier ([A-Za-z0-9_-]+)");
	}
	if (QuackapiConsumeKeyword(rest, "WITH")) {
		string only_with_run;
		error = QuackapiConsumeOptions(rest, [&](const string &key, const string &value) {
			if (key == "at_once" || key == "lane" || key == "timeout") {
				only_with_run = key;
			}
			return ApplyQueueOption(queue, key, value);
		});
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		if (!only_with_run.empty() && !queue.runs_sql) {
			return ParserExtensionParseResult(only_with_run +
			                                  " needs run = 'sql': other queues are worked by who calls "
			                                  "quackapi_dequeue");
		}
		if (queue.runs_sql && queue.keep_sec == 0) {
			queue.keep_sec = KEEP_SQL_JOBS_SEC;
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
	if (!QuackapiGetTenant(context).empty()) {
		throw InvalidInputException("Queues belong to every tenant, so a tenant's SQL cannot change them");
	}
	if (drop) {
		if (!state.DropQueue(queue.name)) {
			throw InvalidInputException("Queue \"%s\" does not exist", queue.name);
		}
		return StringUtil::Format("Dropped queue %s", queue.name);
	}
	// Durable jobs table lives in the user's catalog / .db file.
	EnsureQuackapiJobsTable(*context.db);
	if (queue.runs_sql) {
		QuackapiEnsureQueueRunsTable(*context.db);
		if (!queue.lane.empty()) {
			state.Lanes().Get(queue.lane);
		}
	}
	state.AddQueue(queue, or_replace);
	auto message = StringUtil::Format("Queue %s: max_attempts=%d visibility_timeout=%ds", queue.name,
	                                  queue.max_attempts, queue.visibility_timeout_sec);
	if (queue.runs_sql) {
		message += StringUtil::Format(" run=sql at_once=%d", queue.at_once);
		state.JobSignal()->Notify();
	}
	return message;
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

//===--------------------------------------------------------------------===//
// quackapi_dequeue(queue [, n]) table function — claim jobs
//===--------------------------------------------------------------------===//

//! Recover every expired delivery in a queue. This deliberately does not use
//! a queue-wide "live lease" gate: one active job must never delay recovery of
//! another job whose lease already expired.
void RecoverExpiredJobs(Connection &con, const string &queue_name) {
	// A timed-out final delivery is terminal. Other timed-out deliveries become pending and can be claimed after this.
	// A legacy database can contain an exhausted pending row from the old expiry path. It is dead too, so an upgrade
	// cannot create attempt max_attempts + 1.
	CheckQuery(con.Query("UPDATE quackapi_jobs SET "
	                     "status = CASE WHEN attempts >= max_attempts THEN 'dead' ELSE 'pending' END, "
	                     "visible_at = " QUACKAPI_UTC_NOW ", updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL, "
	                     "last_error = CASE WHEN attempts < max_attempts THEN last_error "
	                     "WHEN status = 'running' THEN 'visibility lease expired after maximum attempts' "
	                     "ELSE coalesce(last_error, 'attempt limit reached before delivery') END "
	                     "WHERE queue = " +
	                     QuackapiQuoteLiteral(queue_name) +
	                     " AND ((status = 'pending' AND attempts >= max_attempts) OR "
	                     "(status = 'running' AND visible_at <= " QUACKAPI_UTC_NOW " AND " +
	                     QuackapiState::Get(*con.context->db).HeldJobs().Others() + "))"),
	           "dequeue expiry sweep");
}

//! Its column in what ClaimJobs() answers. Not a column of quackapi_dequeue: only for the order.
constexpr idx_t PRIORITY = 9;

//! Claims up to `count` jobs: the values of the columns of each, in the order in which they are due. `condition`
//! narrows the claim: SQL over the columns of quackapi_jobs. The caller has the claim mutex. It lives on QuackapiState
//! (one per DatabaseInstance) so static and loadable extension copies serialize claims, expiry recovery, and delivery
//! transitions through the same mutex.
vector<vector<Value>> ClaimJobs(Connection &con, const QuackapiQueue &queue, int32_t count, const string &condition) {
	RecoverExpiredJobs(con, queue.name);
	const auto name = QuackapiQuoteLiteral(queue.name);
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
	                       // Of the jobs with one key, only the first that has not ended.
	                       "    AND (key IS NULL OR id IN (SELECT min(id) FROM quackapi_jobs WHERE queue = %s AND key "
	                       "IS NOT NULL AND status IN ('pending', 'running') GROUP BY key "
	                       // One that was added earlier can become visible later, when its transaction commits.
	                       "HAVING count(*) FILTER (status = 'running') = 0)) "
	                       "    AND (%s) "
	                       "  ORDER BY priority DESC NULLS LAST, id LIMIT %d"
	                       ") "
	                       "AND status = 'pending' "
	                       "RETURNING id, queue, payload, status, attempts, max_attempts, visible_at, last_error, "
	                       "delivery_generation, coalesce(priority, 0)",
	                       queue.visibility_timeout_sec, name, name, condition, count);
	auto claimed = con.Query(sql);
	// Concurrent claim on the same tuple — retry; do not surface 422 Conflict.
	for (int retries = 7; retries > 0 && claimed->HasError() && StringUtil::Contains(claimed->GetError(), "Conflict");
	     retries--) {
		claimed = con.Query(sql);
	}
	auto jobs = QuackapiRows(*CheckQuery(std::move(claimed), "dequeue"));
	std::sort(jobs.begin(), jobs.end(), [](const vector<Value> &a, const vector<Value> &b) {
		const auto left = a[PRIORITY].GetValue<int32_t>();
		const auto right = b[PRIORITY].GetValue<int32_t>();
		return left != right ? left > right : a[0].GetValue<int64_t>() < b[0].GetValue<int64_t>();
	});
	return jobs;
}

//! One entry per job with the values of its columns.
vector<vector<Value>> DequeueJobs(ClientContext &context, const vector<Value> &arguments) {
	auto queue_name = arguments[0].GetValue<string>();
	int32_t n = arguments.size() > 1 && !arguments[1].IsNull() ? arguments[1].GetValue<int32_t>() : 1;
	if (n < 1) {
		throw InvalidInputException("quackapi_dequeue: n must be >= 1");
	}
	if (n > 1000) {
		throw InvalidInputException("quackapi_dequeue: n max is 1000");
	}
	const auto queue = RequireQueue(*context.db, queue_name);
	std::lock_guard<std::mutex> claim_lock(QuackapiState::Get(*context.db).DequeueClaimMutex());
	Connection con(*context.db);
	return ClaimJobs(con, queue, n, "true");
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
// Changing a job
//===--------------------------------------------------------------------===//

//! The delivery is still this worker's: not finished and not claimed again. quackapi_dequeue promises that it ends with
//! its lease. quackapi's own workers keep it until somebody else takes the job: after the machine slept or its clock
//! was set, their lease has run out, but as long as nobody noticed there is no reason to do the work twice.
string HeldDelivery(const QuackapiDelivery &delivery) {
	return StringUtil::Format("id = %lld AND queue = %s AND status = 'running' AND delivery_generation = %lld%s",
	                          static_cast<long long>(delivery.job_id), QuackapiQuoteLiteral(delivery.queue.name),
	                          static_cast<long long>(delivery.generation),
	                          delivery.held ? "" : " AND visible_at > " QUACKAPI_UTC_NOW);
}

//! Updates the one job that meets `which`, and runs `also` in the same transaction if that ended it. Returns its new
//! status, or 'stale' when there is none.
string ChangeJob(DatabaseInstance &db, const string &which, const string &changes, const string &what,
                 const quackapi_delivery_step_t &also = nullptr) {
	std::lock_guard<std::mutex> lock(QuackapiState::Get(db).DequeueClaimMutex());
	Connection con(db);
	if (also) {
		con.BeginTransaction();
	}
	auto changed =
	    CheckQuery(con.Query("UPDATE quackapi_jobs SET updated_at = " QUACKAPI_UTC_NOW ", worker_id = NULL, " +
	                         changes + " WHERE " + which + " RETURNING status"),
	               what);
	const auto status =
	    changed->RowCount() == 0 ? string("stale") : changed->Collection().GetValue(0, 0).GetValue<string>();
	if (also) {
		if (status == "done" || status == "dead") {
			also(con);
		}
		con.Commit();
	}
	return status;
}

//===--------------------------------------------------------------------===//
// Scalar functions over those calls
//===--------------------------------------------------------------------===//

//! enqueue(queue, payload [, max_attempts [, priority]], key :=, run_at :=). The jobs of all rows are added at once.
void EnqueueScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto &db = *context.db;
	const auto positional = args.ColumnCount() - 2;
	vector<idx_t> rows;
	vector<Value> queues, payloads, max_attempts, priorities, keys, run_at;
	bool runs_sql = false;
	case_insensitive_map_t<QuackapiQueue> known;
	for (idx_t row = 0; row < args.size(); row++) {
		auto argument = [&](idx_t column) {
			return column < positional ? args.data[column].GetValue(row) : Value();
		};
		const auto name = argument(0);
		const auto payload = argument(1);
		if (name.IsNull() || payload.IsNull()) {
			continue;
		}
		auto queue = known.find(StringValue::Get(name));
		if (queue == known.end()) {
			queue = known.emplace(StringValue::Get(name), RequireQueue(db, StringValue::Get(name))).first;
			if (queue->second.runs_sql && !QuackapiGetTenant(context).empty()) {
				// It would run in the shared database, with every tenant's data in reach.
				throw InvalidInputException("Queue \"%s\" runs SQL, so a tenant cannot add to it", queue->second.name);
			}
			runs_sql = runs_sql || queue->second.runs_sql;
		}
		const auto attempts = argument(2);
		const auto own_attempts = attempts.IsNull() ? 0 : attempts.GetValue<int32_t>();
		const auto priority = argument(3);
		rows.push_back(row);
		queues.emplace_back(queue->second.name);
		payloads.emplace_back(StringValue::Get(payload));
		max_attempts.push_back(Value::INTEGER(own_attempts > 0 ? own_attempts : queue->second.max_attempts));
		priorities.push_back(Value::INTEGER(priority.IsNull() ? 0 : priority.GetValue<int32_t>()));
		const auto key = args.data[positional].GetValue(row);
		keys.push_back(key.IsNull() ? Value(LogicalType::VARCHAR) : Value(key.ToString()));
		run_at.push_back(args.data[positional + 1].GetValue(row));
		if (!run_at.back().IsNull() && !Value::IsFinite(run_at.back().GetValue<timestamp_t>())) {
			throw InvalidInputException("quackapi_enqueue: run_at must be a time, not infinity");
		}
	}
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		FlatVector::SetNull(result, row, true);
	}
	if (rows.empty()) {
		return;
	}
	Connection con(db);
	QuackapiCancellationGuard interrupted(context, [&]() { con.Interrupt(); });
	const auto shared = QuackapiSharedPrefix(con);
	auto numbers = CheckQuery(con.Query("SELECT list(id ORDER BY id) FROM (SELECT nextval(" +
	                                    QuackapiQuoteLiteral(shared + "quackapi_job_seq") + ") AS id FROM range(" +
	                                    std::to_string(rows.size()) + "))"),
	                          "enqueue");
	const auto ids = numbers->Collection().GetValue(0, 0);
	auto list = [](const LogicalType &type, vector<Value> &values) {
		return Value::LIST(type, std::move(values));
	};
	CheckQuery(
	    con.Query(
	        "INSERT INTO " + shared +
	            "quackapi_jobs (id, queue, payload, status, attempts, max_attempts, priority, key, visible_at, "
	            "created_at, "
	            "updated_at) SELECT id, queue, payload, 'pending', 0, max_attempts, priority, key, "
	            "coalesce(make_timestamp(epoch_us(run_at)), " QUACKAPI_UTC_NOW "), " QUACKAPI_UTC_NOW
	            ", " QUACKAPI_UTC_NOW " FROM (SELECT unnest(?::BIGINT[]) AS id, unnest(?::VARCHAR[]) AS queue, "
	            "unnest(?::VARCHAR[]) AS payload, "
	            "unnest(?::INTEGER[]) AS max_attempts, unnest(?::INTEGER[]) AS priority, unnest(?::VARCHAR[]) AS key, "
	            "unnest(?::TIMESTAMPTZ[]) AS run_at)",
	        ids, list(LogicalType::VARCHAR, queues), list(LogicalType::VARCHAR, payloads),
	        list(LogicalType::INTEGER, max_attempts), list(LogicalType::INTEGER, priorities),
	        list(LogicalType::VARCHAR, keys), list(LogicalType::TIMESTAMP_TZ, run_at)),
	    "enqueue");
	auto &numbered = ListValue::GetChildren(ids);
	for (idx_t i = 0; i < rows.size(); i++) {
		result.SetValue(rows[i], numbered[i]);
	}
	if (runs_sql) {
		QuackapiState::Get(db).JobSignal()->Notify();
	}
}

//! The delivery that the arguments (queue, job_id, delivery_generation) name.
QuackapiDelivery DeliveryArgument(DatabaseInstance &db, const vector<Value> &arguments) {
	QuackapiDelivery delivery;
	delivery.queue = RequireQueue(db, StringValue::Get(arguments[0]));
	delivery.job_id = arguments[1].GetValue<int64_t>();
	delivery.generation = arguments[2].GetValue<int64_t>();
	return delivery;
}

//! ack(queue, job_id, delivery_generation)
void AckScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	QuackapiCallPerRow(args, state, result, 3, [](DatabaseInstance &db, const vector<Value> &a) {
		return Value::BOOLEAN(QuackapiFinishJob(db, DeliveryArgument(db, a), nullptr));
	});
}

//! nack(queue, job_id, delivery_generation [, requeue [, error]])
void NackScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	QuackapiCallPerRow(args, state, result, 3, [](DatabaseInstance &db, const vector<Value> &a) {
		auto requeue = a.size() <= 3 || a[3].IsNull() || a[3].GetValue<bool>();
		auto error = a.size() > 4 && !a[4].IsNull() ? StringValue::Get(a[4]) : string();
		return Value(QuackapiFailJob(db, DeliveryArgument(db, a), requeue, error));
	});
}

//! renew(queue, job_id, delivery_generation)
void RenewScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	QuackapiCallPerRow(args, state, result, 3, [](DatabaseInstance &db, const vector<Value> &a) {
		return Value::BOOLEAN(QuackapiRenewJob(db, DeliveryArgument(db, a)));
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
	return std::shared_ptr<void>(this, [self, job_id](void *) {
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
	if (table && std::none_of(table->columns.begin(), table->columns.end(),
	                          [](const ColumnDefinition &column) { return column.GetName() == Identifier("key"); })) {
		EnsureQuackapiJobsTable(db);
	}
}

int64_t QuackapiInsertJob(Connection &con, const QuackapiQueue &queue, const string &payload, int32_t priority) {
	const auto shared = QuackapiSharedPrefix(con);
	return CheckQuery(con.Query(StringUtil::Format(
	                      "INSERT INTO %squackapi_jobs "
	                      "(id, queue, payload, status, attempts, max_attempts, priority, visible_at, created_at, "
	                      "updated_at) "
	                      "SELECT nextval(%s), %s, %s, 'pending', 0, %d, %d, " QUACKAPI_UTC_NOW ", " QUACKAPI_UTC_NOW
	                      ", " QUACKAPI_UTC_NOW " "
	                      "RETURNING id",
	                      shared, QuackapiQuoteLiteral(shared + "quackapi_job_seq"), QuackapiQuoteLiteral(queue.name),
	                      QuackapiQuoteLiteral(payload), queue.max_attempts, priority)),
	                  "enqueue")
	    ->Collection()
	    .GetValue(0, 0)
	    .GetValue<int64_t>();
}

bool QuackapiCancelJob(DatabaseInstance &db, int64_t job_id, const string &error,
                       const quackapi_delivery_step_t &also) {
	return ChangeJob(db, "id = " + std::to_string(job_id) + " AND status IN ('pending', 'running')",
	                 "status = 'dead', visible_at = " QUACKAPI_UTC_NOW ", last_error = " + QuackapiQuoteLiteral(error),
	                 "cancel", also) != "stale";
}

vector<QuackapiDelivery> QuackapiClaimJobs(DatabaseInstance &db, const QuackapiQueue &queue, const string &condition,
                                           int32_t count) {
	vector<QuackapiDelivery> claimed;
	Connection con(db);
	// Most polls find nothing: look before taking the lock and writing.
	auto due = CheckQuery(con.Query("SELECT 1 FROM quackapi_jobs WHERE queue = " + QuackapiQuoteLiteral(queue.name) +
	                                " AND " + QuackapiJobsToClaim(db) + " LIMIT 1"),
	                      "poll");
	if (due->RowCount() == 0) {
		return claimed;
	}
	auto &state = QuackapiState::Get(db);
	std::lock_guard<std::mutex> claim_lock(state.DequeueClaimMutex());
	for (auto &job : ClaimJobs(con, queue, count, condition)) {
		QuackapiDelivery delivery;
		delivery.queue = queue;
		delivery.job_id = job[0].GetValue<int64_t>();
		delivery.payload = job[2].GetValue<string>();
		delivery.attempt = job[4].GetValue<int32_t>();
		delivery.max_attempts = job[5].GetValue<int32_t>();
		delivery.generation = job[8].GetValue<int64_t>();
		delivery.held = state.HeldJobs().Hold(delivery.job_id);
		claimed.push_back(std::move(delivery));
	}
	return claimed;
}

bool QuackapiFinishJob(DatabaseInstance &db, const QuackapiDelivery &delivery, const quackapi_delivery_step_t &also) {
	return ChangeJob(db, HeldDelivery(delivery), "status = 'done'", "ack", also) != "stale";
}

string QuackapiFailJob(DatabaseInstance &db, const QuackapiDelivery &delivery, bool retry, const string &error,
                       const quackapi_delivery_step_t &when_dead) {
	const string retries = retry ? "attempts < max_attempts" : "false";
	// Exponential: base^min(attempts, 6), at most an hour. A base of 0 means an immediate retry.
	return ChangeJob(db, HeldDelivery(delivery),
	                 "status = CASE WHEN " + retries +
	                     " THEN 'pending' ELSE 'dead' END, visible_at = " QUACKAPI_UTC_NOW " + to_seconds(CASE WHEN " +
	                     retries + " THEN least(pow(" + std::to_string(delivery.queue.backoff_base_sec) +
	                     ", least(attempts, 6)), 3600) ELSE 0 END), last_error = " +
	                     QuackapiQuoteLiteral(error.empty() ? "nack" : error),
	                 "nack", when_dead);
}

void QuackapiReturnJob(DatabaseInstance &db, const QuackapiDelivery &delivery) {
	ChangeJob(db, HeldDelivery(delivery), "status = 'pending', attempts = attempts - 1, visible_at = " QUACKAPI_UTC_NOW,
	          "return");
}

bool QuackapiRenewJob(DatabaseInstance &db, const QuackapiDelivery &delivery) {
	return ChangeJob(db, HeldDelivery(delivery),
	                 "visible_at = " QUACKAPI_UTC_NOW " + to_seconds(" +
	                     std::to_string(delivery.queue.visibility_timeout_sec) + ")",
	                 "renew") != "stale";
}

idx_t QuackapiPurgeQueue(Connection &con, const string &queue, int64_t keep_sec, idx_t limit, const string &condition) {
	return CheckQuery(con.Query(StringUtil::Format(
	                      "DELETE FROM quackapi_jobs WHERE id IN (SELECT id FROM quackapi_jobs WHERE queue = %s "
	                      "AND status IN ('done', 'dead') AND (%s) AND updated_at <= " QUACKAPI_UTC_NOW
	                      " - to_seconds(%lld) LIMIT %llu) "
	                      "RETURNING 1",
	                      QuackapiQuoteLiteral(queue), condition, static_cast<long long>(keep_sec),
	                      static_cast<unsigned long long>(limit))),
	                  "purge")
	    ->RowCount();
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
	// enqueue(queue, payload [, max_attempts [, priority]], key :=, run_at :=)
	ScalarFunctionSet enqueue_set("quackapi_enqueue");
	for (auto &payload : {LogicalType(LogicalType::VARCHAR), LogicalType::JSON()}) {
		for (idx_t optional = 0; optional <= 2; optional++) {
			vector<LogicalType> arguments {LogicalType::VARCHAR, payload};
			arguments.resize(2 + optional, LogicalType::INTEGER);
			auto enqueue = QueueMutation(
			    ScalarFunction("quackapi_enqueue", std::move(arguments), LogicalType::BIGINT, EnqueueScalar));
			// NULL for max_attempts means the queue's.
			enqueue.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
			enqueue.GetSignature().AddKeywordOnly("key", LogicalType::ANY, Value());
			enqueue.GetSignature().AddKeywordOnly("run_at", LogicalType::TIMESTAMP_TZ,
			                                      Value(LogicalType::TIMESTAMP_TZ));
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
	QuackapiRegister(loader,
	                 QuackapiListing<QueueEntry>::Function(
	                     "quackapi_queues", {},
	                     {{"name", LogicalType::VARCHAR},
	                      {"depth", LogicalType::BIGINT},
	                      {"in_flight", LogicalType::BIGINT},
	                      {"dead", LogicalType::BIGINT},
	                      {"max_attempts", LogicalType::INTEGER},
	                      {"visibility_timeout_sec", LogicalType::INTEGER},
	                      {"backoff_base_sec", LogicalType::INTEGER},
	                      {"run", LogicalType::VARCHAR},
	                      {"at_once", LogicalType::INTEGER},
	                      {"lane", LogicalType::VARCHAR}},
	                     SnapshotQueueEntries, [](const QueueEntry &entry) -> vector<Value> {
		                     const auto &queue = entry.queue;
		                     return {Value(queue.name),
		                             Value::BIGINT(entry.depth),
		                             Value::BIGINT(entry.in_flight),
		                             Value::BIGINT(entry.dead),
		                             Value::INTEGER(queue.max_attempts),
		                             Value::INTEGER(queue.visibility_timeout_sec),
		                             Value::INTEGER(queue.backoff_base_sec),
		                             queue.runs_sql ? Value("sql") : Value(LogicalType::VARCHAR),
		                             queue.runs_sql ? Value::INTEGER(queue.at_once) : Value(LogicalType::INTEGER),
		                             queue.lane.empty() ? Value(LogicalType::VARCHAR) : Value(queue.lane)};
	                     }));
}

} // namespace duckdb
