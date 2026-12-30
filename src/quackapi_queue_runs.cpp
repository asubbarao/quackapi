//===----------------------------------------------------------------------===//
// CREATE QUEUE ... WITH (run = 'sql'): a running server runs each payload as SQL, through quackapi_selfdispatch
//===----------------------------------------------------------------------===//
#include "quackapi_jobs.hpp"

#include <algorithm>
#include <cstdio>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_server.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! The answer of a run is kept up to this size. A longer one belongs in a table, which the SQL itself can write.
constexpr idx_t MAX_KEPT_ANSWER = 65536;

unique_ptr<QueryResult> Checked(unique_ptr<QueryResult> result) {
	if (result->HasError()) {
		result->ThrowError();
	}
	return result;
}

//! One try at a job.
struct QueueRun {
	//! 0 when it was stopped before it had an answer.
	int32_t status = 0;
	Value started_at = Value(LogicalType::TIMESTAMP_TZ);
	Value elapsed_ms = Value(LogicalType::DOUBLE);
	string error;
	Value answer = Value(LogicalType::VARCHAR);

	bool Succeeded() const {
		return status >= 200 && status < 400;
	}
	//! Text that DuckDB cannot read is as wrong the next time, and an answer that is too large as large. Everything
	//! else can be better then, such as a table that somebody creates meanwhile.
	bool RetryHelps() const {
		return status != 507 && !StringUtil::StartsWith(error, "Parser Error") &&
		       !StringUtil::StartsWith(error, "Binder Error");
	}
};

void KeepRun(DatabaseInstance &db, const QuackapiDelivery &delivery, const QueueRun &run) {
	QuackapiEnsureQueueRunsTable(db);
	Connection con(db);
	Checked(con.Query("INSERT INTO quackapi_queue_runs SELECT ?, ?, ?, ?::TIMESTAMPTZ, ?, ?, ?, ?",
	                  Value::BIGINT(delivery.job_id), Value(delivery.queue.name), Value::INTEGER(delivery.attempt),
	                  run.started_at, run.elapsed_ms,
	                  run.status == 0 ? Value(LogicalType::INTEGER) : Value::INTEGER(run.status),
	                  run.error.empty() ? Value(LogicalType::VARCHAR) : Value(run.error), run.answer));
}

} // namespace

void QuackapiEnsureQueueRunsTable(DatabaseInstance &db) {
	Connection con(db);
	if (con.TableInfo("quackapi_queue_runs")) {
		return;
	}
	Checked(con.Query("CREATE TABLE IF NOT EXISTS quackapi_queue_runs (job_id BIGINT NOT NULL, queue VARCHAR NOT NULL, "
	                  "attempt INTEGER NOT NULL, started_at TIMESTAMPTZ, elapsed_ms DOUBLE, status INTEGER, "
	                  "error VARCHAR, answer VARCHAR)"));
}

void QuackapiJobRunner::RunSqlJob(const shared_ptr<DatabaseInstance> &db,
                                  const std::shared_ptr<QuackapiJobLease> &lease, QuackapiLaneTurn &turn) {
	const auto &delivery = lease->delivery;
	const LeaseEnd end {*this, lease};
	QueueRun run;
	const bool started = !lease->Stopped();
	if (started) {
		try {
			Connection con(*db);
			if (turn.Gate()) {
				QuackapiSetLanes(con, {turn.Gate()});
			}
			struct Watch {
				QuackapiJobLease &lease;
				Watch(QuackapiJobLease &lease_p, Connection &con) : lease(lease_p) {
					lease.OnStop([&con]() { con.Interrupt(); });
				}
				~Watch() {
					lease.OnStop(nullptr);
				}
			} watch(*lease, con);
			// The table form, which needs none of DuckDB's threads while its SQL waits.
			auto receipt = Checked(con.Query(StringUtil::Format(
			    "SELECT status, started_at, elapsed_ms, error, body FROM quackapi_selfdispatch(%s, timeout_ms := %lld, "
			    "params := {job_id: %lld::BIGINT, attempt: %d})",
			    QuackapiQuoteLiteral(delivery.payload), static_cast<long long>(delivery.queue.timeout_ms),
			    static_cast<long long>(delivery.job_id), delivery.attempt)));
			auto get = [&](idx_t column) {
				return receipt->Collection().GetValue(column, 0);
			};
			run.status = get(0).GetValue<int32_t>();
			run.started_at = get(1);
			run.elapsed_ms = get(2);
			run.error = get(3).IsNull() ? string() : get(3).GetValue<string>();
			if (run.Succeeded() && !get(4).IsNull() && StringValue::Get(get(4)).size() <= MAX_KEPT_ANSWER) {
				run.answer = get(4);
			}
		} catch (const std::exception &ex) {
			run.error = lease->Lost()      ? "another worker took over"
			            : lease->Stopped() ? "the server stopped while this was running"
			                               : ErrorData(ex).Message();
		}
	}
	turn.End();
	if (started) {
		try {
			KeepRun(*db, delivery, run);
		} catch (const std::exception &ex) {
			// The job counts, not its history.
			fprintf(stderr, "quackapi: could not keep a run of queue %s: %s\n", delivery.queue.name.c_str(), ex.what());
		}
	}
	if (lease->Lost()) {
		return;
	}
	string error;
	const bool written = Conclude(
	    *lease,
	    [&]() {
		    if (run.Succeeded()) {
			    QuackapiFinishJob(*db, delivery, nullptr);
		    } else if (lease->Stopped()) {
			    GiveBack(*db, delivery, started);
		    } else {
			    QuackapiFailJob(*db, delivery, run.RetryHelps(), run.error);
		    }
	    },
	    error);
	if (!written) {
		fprintf(stderr, "quackapi: could not write down how job %lld of queue %s ended: %s\n",
		        static_cast<long long>(delivery.job_id), delivery.queue.name.c_str(), error.c_str());
	}
}

std::chrono::steady_clock::time_point QuackapiJobRunner::StartSqlJobs(const shared_ptr<DatabaseInstance> &db,
                                                                      std::vector<std::unique_ptr<SqlRun>> &runs) {
	auto next = std::chrono::steady_clock::time_point::max();
	auto &state = QuackapiState::Get(*db);
	// quackapi_selfdispatch refuses all SQL then. The jobs wait, and use up no attempts.
	const bool refused = !state.SnapshotRowAccessBindings().empty() || !state.SnapshotMaskingBindings().empty();
	for (auto &queue : state.SnapshotQueues()) {
		if (!queue.runs_sql || refused) {
			continue;
		}
		auto running = std::count_if(runs.begin(), runs.end(), [&](const std::unique_ptr<SqlRun> &run) {
			return !run->ended && run->queue == queue.name;
		});
		// Without its lane there would be no limit, so the jobs wait until it is there again.
		auto gate = queue.lane.empty() ? nullptr : state.Lanes().Find(queue.lane);
		if (stopping || running >= queue.at_once || (!queue.lane.empty() && !gate)) {
			continue;
		}
		std::vector<QuackapiLaneTurn> turns;
		for (; running < queue.at_once; running++) {
			if (gate) {
				std::chrono::steady_clock::time_point look_again;
				if (!gate->TryStart(look_again)) {
					next = std::min(next, look_again);
					break;
				}
			}
			turns.emplace_back(gate);
		}
		if (turns.empty()) {
			continue;
		}
		struct GiveBackTurns {
			std::vector<QuackapiLaneTurn> &turns;
			~GiveBackTurns() {
				for (auto &turn : turns) {
					turn.NotUsed();
				}
			}
		} give_back {turns};
		std::vector<std::shared_ptr<QuackapiJobLease>> leases_taken;
		for (auto &delivery : QuackapiClaimJobs(*db, queue, "true", static_cast<int32_t>(turns.size()))) {
			leases_taken.push_back(Hold(std::move(delivery)));
		}
		for (idx_t i = 0; i < leases_taken.size(); i++) {
			auto &lease = leases_taken[i];
			auto run = std::unique_ptr<SqlRun>(new SqlRun());
			run->queue = queue.name;
			auto &ended = run->ended;
			auto turn = std::make_shared<QuackapiLaneTurn>(std::move(turns[i]));
			working++;
			try {
				run->thread = std::thread([this, held_db = db, lease, turn, &ended]() mutable {
					try {
						RunSqlJob(held_db, lease, *turn);
					} catch (const std::exception &ex) {
						fprintf(stderr, "quackapi: background worker: %s\n", ErrorData(ex).Message().c_str());
					}
					lease.reset();
					held_db.reset();
					ended = true;
					working--;
					{
						std::lock_guard<std::mutex> guard(signal->mutex);
						sql_job_ended = true;
					}
					signal->changed.notify_all();
				});
			} catch (const std::exception &) {
				// The system has no thread to spare. Later, then.
				working--;
				turn->NotUsed();
				for (; i < leases_taken.size(); i++) {
					GiveBack(*db, leases_taken[i]->delivery, false);
					Release(leases_taken[i]);
				}
				return std::chrono::steady_clock::now() + std::chrono::seconds(1);
			}
			runs.push_back(std::move(run));
		}
	}
	return next;
}

void QuackapiJobRunner::RunSqlQueues() {
	std::vector<std::unique_ptr<SqlRun>> runs;
	uint64_t seen = 0;
	while (!stopping) {
		{
			std::lock_guard<std::mutex> guard(signal->mutex);
			seen = signal->count;
			sql_job_ended = false;
		}
		for (auto run = runs.begin(); run != runs.end();) {
			if ((*run)->ended) {
				(*run)->thread.join();
				run = runs.erase(run);
			} else {
				++run;
			}
		}
		auto next = std::chrono::steady_clock::time_point::max();
		{
			auto db = db_ptr.lock();
			if (!db) {
				break;
			}
			try {
				next = StartSqlJobs(db, runs);
			} catch (const std::exception &ex) {
				fprintf(stderr, "quackapi: background worker: %s\n", ErrorData(ex).Message().c_str());
			}
		}
		std::unique_lock<std::mutex> guard(signal->mutex);
		// KeepLeases() looks for jobs that nobody announced, such as a retry that is due. The hour keeps the clock's
		// arithmetic away from its end.
		signal->changed.wait_until(guard, std::min(next, std::chrono::steady_clock::now() + std::chrono::hours(1)),
		                           [&]() { return stopping || sql_job_ended || signal->count != seen; });
	}
	for (auto &run : runs) {
		run->thread.join();
	}
}

//===--------------------------------------------------------------------===//
// quackapi_queue_runs([queue])
//===--------------------------------------------------------------------===//

namespace {

vector<vector<Value>> ListQueueRuns(ClientContext &context, const vector<Value> &arguments) {
	if (!QuackapiGetTenant(context).empty()) {
		QuackapiThrowAnswer(403, "quackapi_queue_runs() lists the jobs of every tenant");
	}
	vector<vector<Value>> runs;
	Connection con(*context.db);
	if (!con.TableInfo("quackapi_queue_runs")) {
		return runs;
	}
	const string only = arguments.empty() ? "true"
	                    : arguments[0].IsNull()
	                        ? "false"
	                        : "lower(r.queue) = lower(" + QuackapiQuoteLiteral(StringValue::Get(arguments[0])) + ")";
	auto result =
	    Checked(con.Query("SELECT r.job_id, r.queue, r.attempt, r.started_at, r.elapsed_ms, r.status, r.error, "
	                      "r.answer, j.payload, j.status, j.key FROM quackapi_queue_runs r LEFT JOIN "
	                      "quackapi_jobs j ON j.id = r.job_id WHERE " +
	                      only + " ORDER BY r.started_at, r.job_id, r.attempt"));
	for (idx_t row = 0; row < result->RowCount(); row++) {
		vector<Value> run;
		for (idx_t column = 0; column < result->ColumnCount(); column++) {
			run.push_back(result->Collection().GetValue(column, row));
		}
		runs.push_back(std::move(run));
	}
	return runs;
}

} // namespace

void RegisterQuackapiQueueRunFunctions(ExtensionLoader &loader) {
	TableFunctionSet set("quackapi_queue_runs");
	for (auto &arguments : {vector<LogicalType>(), vector<LogicalType> {LogicalType::VARCHAR}}) {
		set.AddFunction(QuackapiListing<vector<Value>>::Function("quackapi_queue_runs", arguments,
		                                                         {{"job_id", LogicalType::BIGINT},
		                                                          {"queue", LogicalType::VARCHAR},
		                                                          {"attempt", LogicalType::INTEGER},
		                                                          {"started_at", LogicalType::TIMESTAMP_TZ},
		                                                          {"elapsed_ms", LogicalType::DOUBLE},
		                                                          {"status", LogicalType::INTEGER},
		                                                          {"error", LogicalType::VARCHAR},
		                                                          {"answer", LogicalType::VARCHAR},
		                                                          {"sql", LogicalType::VARCHAR},
		                                                          {"job_status", LogicalType::VARCHAR},
		                                                          {"key", LogicalType::VARCHAR}},
		                                                         ListQueueRuns,
		                                                         [](const vector<Value> &run) { return run; }));
	}
	QuackapiRegister(loader, set);
}

} // namespace duckdb
