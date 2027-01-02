#include "quackapi_selfdispatch.hpp"

#include "quackapi_http_fetch.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_query_log.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_server.hpp"
#include "quackapi_stack.hpp"
#include "quackapi_state.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"

#include "httplib.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

namespace {

using steady = std::chrono::steady_clock;
using lane_gate_t = std::shared_ptr<QuackapiLaneGate>;

//! Rows of one call that run at the same time when none of them is in a lane.
constexpr idx_t MAX_TASKS = 32;
//! How long a task waits before it looks again whether its query can go on: at first the shortest, and more the longer
//! nothing happens, so that a query which waits for a minute costs next to nothing.
constexpr auto SHORTEST_QUERY_PAUSE = std::chrono::microseconds(100);
constexpr auto LONGEST_QUERY_PAUSE = std::chrono::microseconds(5000);
//! The same for its lane.
constexpr auto LANE_PAUSE = std::chrono::milliseconds(5);

//! Admitted tasks across calls; OS worker counts belong to DuckDB.
std::atomic<int64_t> exec_tasks_running {0};

//! Reserve up to `wanted` exec tasks without passing `cap`. Never waits, so a full
//! process cannot leave an outer call waiting on inner calls that wait for a thread.
idx_t ReserveExecTasks(idx_t wanted, int64_t cap) {
	auto running = exec_tasks_running.load();
	for (;;) {
		const auto room = cap - running;
		if (room <= 0) {
			return 0;
		}
		const auto take = std::min<int64_t>(room, NumericCast<int64_t>(wanted));
		if (exec_tasks_running.compare_exchange_weak(running, running + take)) {
			return NumericCast<idx_t>(take);
		}
	}
}

//! Retained by the call's native tasks, so a caller that gives up (interrupt, deadline)
//! returns while a row is still blocked in a host call.
struct NativeSqlCallLease {
	shared_ptr<DatabaseInstance> db;
	~NativeSqlCallLease() {
		if (db)
			QuackapiState::Get(*db).EndNativeSqlCall();
	}
	void Acquire(shared_ptr<DatabaseInstance> instance) {
		QuackapiState::Get(*instance).BeginNativeSqlCall();
		db = std::move(instance);
	}
};

//! One text of a row: the row itself, or an element of the list it gave.
struct ExecStatement {
	//! NULL in, NULL out.
	bool skip = false;
	string sql;
	//! A struct whose fields are the values of $name, or NULL.
	Value params;
	//! The lane that it takes a turn in. Empty for none, and for one that the caller is in already.
	lane_gate_t lane;

	bool done = false;
	QuackapiHttpFetchResult receipt;
	//! For the receipt of one that the caller gave up on. Guarded by the call's mutex, as is the start itself.
	bool started = false;
	timestamp_t started_at;
	quackapi_time_t began;
};

struct ExecRow {
	bool skip = false;
	//! A list is answered with a list.
	bool is_list = false;
	vector<ExecStatement> statements;
	//! For each statement, from its start. 0: the call's own limit.
	int64_t timeout_ms = 0;
	bool rollback = false;
	bool keep_going = false;
	//! Taken before the row's task was made, so that no thread waits for it.
	QuackapiLaneTurn turn;
	bool done = false;
	//! When what runs now has to end. Guarded by the call's mutex.
	quackapi_time_t deadline = quackapi_time_t::min();
};

struct ExecCall {
	~ExecCall() {
		JoinStandIn();
	}
	void JoinStandIn() {
		if (stand_in.joinable()) {
			stand_in.join();
		}
	}

	idx_t parent_query_id = DConstants::INVALID_INDEX;
	idx_t parent_connection_id = DConstants::INVALID_INDEX;
	shared_ptr<DatabaseInstance> db;
	vector<ExecRow> rows;
	//! The end of the whole call for rows in no lane and without a time limit of their own.
	quackapi_time_t deadline;
	//! The caller's own end, which nothing passes.
	quackapi_time_t caller_deadline;
	int64_t default_timeout_ms = 0;
	idx_t max_response_bytes = 0;
	//! A served request's budgets, passed on so nested calls apply them too (0: none).
	int64_t serving_timeout_ms = 0;
	int64_t serving_max_response_bytes = 0;
	//! The caller's nesting; rows run one level deeper.
	QuackapiNesting nesting;
	//! The caller's own database, which its rows stay in too.
	string tenant_database;
	//! The lanes that the caller is in.
	vector<lane_gate_t> lanes;
	std::mutex mutex;
	std::condition_variable finished;
	unordered_set<Connection *> running;
	std::atomic<bool> cancelled {false};
	idx_t tasks_done = 0;
	std::atomic<idx_t> tasks_started {0};
	//! Rows that may start. Guarded by the mutex.
	std::deque<idx_t> ready;
	unique_ptr<TaskExecutor> executor;
	//! Runs one of the tasks in place of a thread of DuckDB that idles. See ExecRunner::StandIn.
	std::thread stand_in;
};

QuackapiExecResponse ExecTooDeepResponse(const ExecCall &call) {
	return QuackapiExecErrorResponse(StringUtil::Format(
	    "quackapi_selfdispatch nested past quackapi_max_nesting_depth (%lld)", call.nesting.max_depth));
}

QuackapiExecResponse ExecDetailResponse(int status, const string &detail) {
	QuackapiExecResponse response;
	response.status = status;
	response.body = "{\"detail\":\"" + QuackapiJsonEscape(detail) + "\"}";
	response.headers.emplace_back("Content-Type", "application/json");
	return response;
}

QuackapiExecResponse ExecNotStartedResponse(const string &lane) {
	return ExecDetailResponse(429, "Not started: lane \"" + lane + "\" had no free turn before the deadline");
}

//! The message in the body of an error answer, which is {"detail": "..."} or {"detail": [{"msg": "..."}]}.
string ErrorMessage(const QuackapiExecResponse &response) {
	auto document = QuackapiReadJson(response.body);
	auto detail = document ? yyjson_obj_get(yyjson_doc_get_root(document.get()), "detail") : nullptr;
	if (yyjson_is_arr(detail)) {
		detail = yyjson_obj_get(yyjson_arr_get_first(detail), "msg");
	}
	return yyjson_is_str(detail) ? QuackapiJsonString(detail) : quackapi_httplib::status_message(response.status);
}

QuackapiHttpFetchResult ExecReceipt(QuackapiExecResponse response) {
	QuackapiHttpFetchResult receipt;
	receipt.status = static_cast<HTTPStatusCode>(response.status);
	receipt.reason = quackapi_httplib::status_message(response.status);
	if (response.status >= 400) {
		receipt.request_error = ErrorMessage(response);
	}
	receipt.body = std::move(response.body);
	receipt.typed_result = std::move(response.typed_result);
	for (auto &header : response.headers) {
		receipt.headers.Insert(header.first, header.second);
	}
	receipt.success = true;
	return receipt;
}

//! Keep interrupted operations alive until DuckDB's executor has retired their
//! tasks. Connection teardown drains the native executor before releasing the DB.
//! No worker is detached and no native task references a destroyed caller context.
struct ExecAbandonedRows : public ClientContextState {
	void Add(std::shared_ptr<ExecCall> call) {
		std::lock_guard<std::mutex> guard(mutex);
		for (auto it = calls.begin(); it != calls.end();) {
			if (it->use_count() == 1) {
				it = calls.erase(it);
			} else {
				++it;
			}
		}
		calls.push_back(std::move(call));
	}

	~ExecAbandonedRows() override {
		for (auto &call : calls) {
			if (call->executor) {
				call->executor->CancelAndDrain();
				call->JoinStandIn();
			}
		}
	}

	std::mutex mutex;
	vector<std::shared_ptr<ExecCall>> calls;
};

//! Stop waiting on `call`: no row or statement starts after this, and every running row
//! is interrupted.
void AbandonExecCall(ExecCall &call) {
	std::lock_guard<std::mutex> guard(call.mutex);
	call.cancelled = true;
	// These never start. The call can live for as long as its connection, and must not keep their turns that long.
	for (auto row : call.ready) {
		call.rows[row].turn.NotUsed();
	}
	call.ready.clear();
	for (auto con : call.running) {
		con->Interrupt();
	}
}

//! Outbound calls that a step makes on this thread end at the statement's deadline.
struct ThreadDeadline {
	explicit ThreadDeadline(quackapi_time_t deadline) : previous(QuackapiCurrentDeadline()) {
		QuackapiSetCurrentDeadline(deadline);
	}
	~ThreadDeadline() {
		QuackapiSetCurrentDeadline(previous);
	}
	quackapi_time_t previous;
};

thread_local bool in_native_exec_task = false;

struct NativeExecScope {
	bool previous = in_native_exec_task;
	NativeExecScope() {
		in_native_exec_task = true;
	}
	~NativeExecScope() {
		in_native_exec_task = previous;
	}
};

//! One row, which can be resumed. Submit/Materialize do not run a query; each Step participates in at most one engine
//! task before yielding back to its scheduler. The statements of a list share one connection.
class ExecOperation {
public:
	ExecOperation(ExecCall &call, idx_t row, ClientContext *parent = nullptr)
	    : call(call), row(call.rows[row]), parent(parent), turn(std::move(this->row.turn)) {
		std::lock_guard<std::mutex> guard(call.mutex);
		this->row.deadline = call.caller_deadline;
	}
	~ExecOperation() {
		StopWaiting();
		if (connection) {
			{
				std::lock_guard<std::mutex> guard(call.mutex);
				call.running.erase(connection.get());
			}
			if (!finished) {
				// Closing the result waits for its tasks on other threads. The call's own
				// interrupt may have landed before the statement started, which clears it.
				connection->Interrupt();
			}
		}
	}

	//! True once the row is done.
	bool Step() {
		if (finished) {
			return true;
		}
		if (QuackapiStackRunsLow()) {
			bool done = false;
			QuackapiContinueOnNewStack([&]() { done = Step(); });
			return done;
		}
		if (index == row.statements.size()) {
			return Finish();
		}
		auto &statement = row.statements[index];
		if (statement.skip) {
			index++;
			return false;
		}
		if (!started && !Start(statement)) {
			return finished;
		}
		return Advance(statement);
	}

private:
	bool Stopped() const {
		return call.cancelled || (parent && parent->IsInterrupted());
	}

	//! Takes the statement's turn and sets its deadline. False when it has to wait, or cannot start any more.
	bool Start(ExecStatement &statement) {
		const auto now = steady::now();
		if (Stopped() || now >= call.caller_deadline) {
			End(statement, statement.lane && !turn.Gate() ? ExecNotStartedResponse(statement.lane->Limits().name)
			                                              : QuackapiExecTimeoutResponse());
			return false;
		}
		if (statement.lane && !turn.Gate()) {
			quackapi_time_t look_again;
			if (!statement.lane->TryStart(look_again)) {
				if (!waiting) {
					waiting = statement.lane;
					waiting->CountWaiting(1);
				}
				std::this_thread::sleep_until(std::min(look_again, now + LANE_PAUSE));
				return false;
			}
			StopWaiting();
			turn = QuackapiLaneTurn(statement.lane);
		}
		deadline = call.deadline;
		has_waited = has_waited || statement.lane;
		if (row.timeout_ms > 0 || has_waited) {
			// Waiting for a lane does not count.
			const auto timeout_ms = row.timeout_ms > 0 ? row.timeout_ms : call.default_timeout_ms;
			deadline = std::min(call.caller_deadline, now + std::chrono::milliseconds(timeout_ms));
		}
		began = now;
		started_at = Timestamp::GetCurrentTimestamp();
		started = true;
		std::lock_guard<std::mutex> guard(call.mutex);
		row.deadline = deadline;
		statement.started = true;
		statement.started_at = started_at;
		statement.began = began;
		return true;
	}

	//! Always returns false, but for the last statement's end: the scheduler calls again.
	bool Advance(ExecStatement &statement) {
		NativeExecScope scope;
		ThreadDeadline thread_deadline(deadline);
		try {
			if (Stopped() || steady::now() >= deadline) {
				if (connection) {
					connection->Interrupt();
				}
				return End(statement, QuackapiExecTimeoutResponse());
			}
			if (!prepared) {
				const auto refused = Prepare(statement);
				if (!refused.empty()) {
					return End(statement, QuackapiExecErrorResponse(refused));
				}
				if (call.cancelled) {
					return End(statement, QuackapiExecTimeoutResponse());
				}
			}
			if (!result) {
				result = Submit(statement, std::move(parsed[part]));
				if (!result->HasError()) {
					result->Materialize();
				}
			}
			auto state = result->Poll();
			if (!IsTerminal(state)) {
				state = result->ExecuteTask();
			}
			if (!IsTerminal(state)) {
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					// Another thread has the query's work, or a call to elsewhere. Asking again at once burns a core.
					const auto now = steady::now();
					if (idle_since == quackapi_time_t::min()) {
						idle_since = now;
					}
					const auto idle = std::chrono::duration_cast<std::chrono::microseconds>(now - idle_since);
					std::this_thread::sleep_for(
					    std::min(LONGEST_QUERY_PAUSE, std::max(SHORTEST_QUERY_PAUSE, idle / 16)));
				} else {
					idle_since = quackapi_time_t::min();
				}
				return false;
			}
			// Poll observes readiness; Complete settles the retained handle and its
			// transaction before the following statement can use a DDL/DML result.
			if (!result->HasError()) {
				result->Complete();
			}
			if (result->HasError()) {
				auto error = result->GetError();
				if (parsed.size() > 1) {
					error = StringUtil::Format("Statement %llu of %llu failed: %s", part + 1, parsed.size(), error);
				}
				return End(statement, query_deadline->Expired() ? QuackapiExecTimeoutResponse()
				                                                : QuackapiExecErrorResponse(error));
			}
			if (++part < parsed.size()) {
				result.reset();
				with_values.reset();
				return false;
			}
			auto response = QuackapiExecResult(*result, call.max_response_bytes, true);
			return End(statement, query_deadline->Expired() ? QuackapiExecTimeoutResponse() : std::move(response));
		} catch (std::exception &ex) {
			return End(statement, steady::now() >= deadline ? QuackapiExecTimeoutResponse()
			                                                : QuackapiExecErrorResponse(ErrorData(ex).Message()));
		}
	}

	void Connect() {
		auto opened = make_uniq<Connection>(*call.db);
		QuackapiSetNesting(*opened, call.nesting.Inner());
		QuackapiEnterTenant(*opened, call.tenant_database);
		if (call.serving_timeout_ms > 0) {
			QuackapiSetServingBudget(*opened, call.serving_timeout_ms, call.serving_max_response_bytes);
		}
		connection = std::move(opened);
		std::lock_guard<std::mutex> guard(call.mutex);
		call.running.insert(connection.get());
	}

	//! Everything that comes before the first query of a statement. Answers why it cannot run, or nothing.
	string Prepare(ExecStatement &statement) {
		prepared = true;
		part = 0;
		if (!connection) {
			Connect();
		}
		auto lanes = call.lanes;
		if (statement.lane) {
			lanes.push_back(statement.lane);
		}
		QuackapiSetLanes(*connection, std::move(lanes));
		QuackapiBeginSqlSubmission(*connection, "selfdispatch", call.parent_query_id, call.parent_connection_id);
		// Resumable operations can migrate between scheduler threads.
		// Persist only the connection budget; scope TLS to each Step.
		query_deadline = make_uniq<QuackapiQueryDeadline>(*connection, deadline, parent, false);
		if (row.rollback && !in_transaction) {
			connection->BeginTransaction();
			in_transaction = true;
		}
		if (statement.sql.find('\0') != string::npos) {
			return "SQL text must not contain null bytes";
		}
		parsed = connection->ExtractStatements(statement.sql);
		if (parsed.empty()) {
			return "No statement to execute";
		}
		for (auto &entry : parsed) {
			auto refused = QuackapiNestedStatementError(*entry);
			if (!refused.empty()) {
				return refused;
			}
			if (row.rollback && entry->type == StatementType::TRANSACTION_STATEMENT) {
				return "rollback := true runs everything in a transaction of its own, so the SQL must not have BEGIN, "
				       "COMMIT or ROLLBACK";
			}
		}
		return string();
	}

	unique_ptr<QueryResult> Submit(const ExecStatement &statement, unique_ptr<SQLStatement> parsed_statement) {
		const auto names = parsed_statement->named_param_map;
		if (statement.params.IsNull() || names.empty()) {
			return connection->Submit(std::move(parsed_statement));
		}
		with_values = connection->Prepare(std::move(parsed_statement));
		if (with_values->HasError()) {
			with_values->GetErrorObject().Throw();
		}
		auto &type = statement.params.type();
		auto &values = StructValue::GetChildren(statement.params);
		const bool unnamed = StructType::IsUnnamed(type);
		identifier_map_t<BoundParameterData> given;
		for (idx_t i = 0; i < values.size(); i++) {
			const Identifier name = unnamed ? Identifier(std::to_string(i + 1)) : StructType::GetChildName(type, i);
			// A batch can use a value in one statement and not in another.
			if (names.count(name)) {
				given.emplace(name, BoundParameterData(values[i]));
			}
		}
		return with_values->Submit(given);
	}

	//! Writes down how one statement of the row ended. The rest of a list runs only when this one went well.
	bool End(ExecStatement &statement, QuackapiExecResponse response) {
		const bool failed = response.status >= 400;
		const double seconds = started ? std::chrono::duration<double>(steady::now() - began).count() : 0;
		if (started) {
			if (!connection) {
				Connect();
				QuackapiBeginSqlSubmission(*connection, "selfdispatch", call.parent_query_id,
				                           call.parent_connection_id);
			}
			QuackapiLogSqlSubmission(*connection, statement.sql, started_at, seconds, "selfdispatch", !failed,
			                         response.body);
		}
		result.reset();
		with_values.reset();
		parsed.clear();
		query_deadline.reset();
		turn.End();
		auto receipt = ExecReceipt(std::move(response));
		if (started) {
			receipt.SetTiming(started_at, seconds * 1000);
		}
		const bool out_of_time = Stopped() || steady::now() >= call.caller_deadline;
		std::lock_guard<std::mutex> guard(call.mutex);
		row.deadline = call.caller_deadline;
		statement.receipt = std::move(receipt);
		statement.done = true;
		index++;
		started = false;
		prepared = false;
		if (failed && (!row.keep_going || out_of_time)) {
			for (; index < row.statements.size(); index++) {
				auto &rest = row.statements[index];
				if (!rest.skip) {
					rest.receipt = ExecReceipt(ExecDetailResponse(424, "Not run: an earlier statement failed"));
					rest.done = true;
				}
			}
		}
		return false;
	}

	bool Finish() {
		if (connection && row.rollback && connection->HasActiveTransaction()) {
			try {
				connection->Rollback();
			} catch (std::exception &) {
				// Closing the connection rolls back too.
			}
		}
		std::lock_guard<std::mutex> guard(call.mutex);
		row.done = true;
		finished = true;
		return true;
	}

	void StopWaiting() {
		if (waiting) {
			waiting->CountWaiting(-1);
			waiting.reset();
		}
	}

	ExecCall &call;
	ExecRow &row;
	ClientContext *parent;
	unique_ptr<Connection> connection;
	//! The statement that runs, and the turn it has.
	idx_t index = 0;
	QuackapiLaneTurn turn;
	lane_gate_t waiting;
	bool started = false;
	bool prepared = false;
	//! A lane has kept this row waiting, so the time since the call began says nothing about it.
	bool has_waited = false;
	bool in_transaction = false;
	quackapi_time_t idle_since = quackapi_time_t::min();
	quackapi_time_t deadline;
	quackapi_time_t began;
	timestamp_t started_at;
	unique_ptr<QuackapiQueryDeadline> query_deadline;
	//! Its text can be several statements, of which this one runs.
	vector<unique_ptr<SQLStatement>> parsed;
	idx_t part = 0;
	unique_ptr<PreparedStatement> with_values;
	unique_ptr<QueryResult> result;
	bool finished = false;
};

//! Runs a row on the calling thread, which outlives it.
void RunExecRow(ExecCall &call, idx_t row, ClientContext &caller) {
	ExecOperation operation(call, row, &caller);
	while (!operation.Step()) {
	}
}

class ExecExecutorTask : public BaseExecutorTask {
public:
	ExecExecutorTask(TaskExecutor &executor, std::shared_ptr<ExecCall> call,
	                 std::shared_ptr<NativeSqlCallLease> ownership)
	    : BaseExecutorTask(executor), native_ownership(std::move(ownership)), call(std::move(call)) {
	}
	~ExecExecutorTask() override {
		Release();
	}
	TaskExecutionResult ExecuteTaskStep() override {
		try {
			if (RunStep()) {
				return TaskExecutionResult::TASK_NOT_FINISHED;
			}
		} catch (...) {
			Release();
			throw;
		}
		Release();
		return TaskExecutionResult::TASK_FINISHED;
	}
	void Cancel() override {
		Release();
	}
	string TaskType() const override {
		return "QuackapiExec";
	}

private:
	//! False once no row is left for this task.
	bool RunStep() {
		if (!began) {
			began = true;
			call->tasks_started++;
		}
		if (call->cancelled) {
			return false;
		}
		if (!operation) {
			idx_t row;
			{
				std::lock_guard<std::mutex> guard(call->mutex);
				if (call->ready.empty()) {
					return false;
				}
				row = call->ready.front();
				call->ready.pop_front();
			}
			operation = make_uniq<ExecOperation>(*call, row);
		}
		if (operation->Step()) {
			operation.reset();
		}
		return true;
	}
	//! Drop every reference to the call and its database before the executor counts this
	//! task as finished. From then on a drain may return and the database close, while a
	//! scheduler thread still holds the task: the last reference dropped there would destroy
	//! the database from one of its own threads, which cannot join itself.
	void Release() {
		if (!call) {
			return;
		}
		operation.reset();
		native_ownership.reset();
		exec_tasks_running--;
		{
			std::lock_guard<std::mutex> guard(call->mutex);
			call->tasks_done++;
			call->finished.notify_one();
		}
		call.reset();
	}
	std::shared_ptr<NativeSqlCallLease> native_ownership;
	std::shared_ptr<ExecCall> call;
	unique_ptr<ExecOperation> operation;
	bool began = false;
};

//===--------------------------------------------------------------------===//
// Reading the arguments
//===--------------------------------------------------------------------===//

struct ExecArguments {
	Value sql;
	Value params;
	Value timeout_ms;
	Value lane;
	Value rollback;
	Value keep_going;
};

std::shared_ptr<ExecCall> NewExecCall(ClientContext &context, idx_t count) {
	auto call = std::make_shared<ExecCall>();
	call->db = context.db;
	call->parent_query_id = context.transaction.GetActiveQuery();
	call->parent_connection_id = context.GetConnectionId();
	call->rows.resize(count);
	int64_t timeout_ms = 0;
	int64_t max_response_bytes = 0;
	if (QuackapiGetServingBudget(context, timeout_ms, max_response_bytes)) {
		call->serving_timeout_ms = timeout_ms;
		call->serving_max_response_bytes = max_response_bytes;
	} else {
		timeout_ms = QuackapiPositiveSetting(context, "quackapi_query_timeout_ms", 30000);
		max_response_bytes = QuackapiPositiveSetting(context, "quackapi_max_response_bytes", 16 * 1024 * 1024);
	}
	call->max_response_bytes = NumericCast<idx_t>(max_response_bytes);
	call->default_timeout_ms = timeout_ms;
	call->caller_deadline = QuackapiContextDeadline(context);
	call->deadline = std::min(call->caller_deadline, steady::now() + std::chrono::milliseconds(timeout_ms));
	call->nesting = QuackapiGetNesting(context);
	call->tenant_database = QuackapiGetTenant(context);
	call->lanes = QuackapiGetLanes(context);
	return call;
}

void CheckParams(const Value &params) {
	if (!params.IsNull() && params.type().id() != LogicalTypeId::STRUCT && params.type().id() != LogicalTypeId::TUPLE) {
		throw InvalidInputException("params must be a struct with a field for each $name, such as {id: 7}, not %s",
		                            params.type().ToString());
	}
}

ExecRow ReadRow(ClientContext &context, ExecCall &call, const ExecArguments &arguments) {
	ExecRow row;
	row.is_list = arguments.sql.type().id() == LogicalTypeId::LIST;
	if (arguments.sql.IsNull()) {
		row.skip = true;
		return row;
	}
	const auto sqls = row.is_list ? ListValue::GetChildren(arguments.sql) : vector<Value> {arguments.sql};
	//! One value for each statement, or the same for all.
	auto for_each = [&](const Value &value, const char *name) -> vector<Value> {
		if (!row.is_list || value.IsNull() || value.type().id() != LogicalTypeId::LIST) {
			return vector<Value>(sqls.size(), value);
		}
		auto values = ListValue::GetChildren(value);
		if (values.size() != sqls.size()) {
			throw InvalidInputException("%s has %llu entries for %llu statements", name, values.size(), sqls.size());
		}
		return values;
	};
	const auto params = for_each(arguments.params, "params");
	const auto lanes = for_each(arguments.lane, "lane");
	for (idx_t i = 0; i < sqls.size(); i++) {
		ExecStatement statement;
		statement.skip = sqls[i].IsNull();
		if (!statement.skip) {
			statement.sql = sqls[i].GetValue<string>();
		}
		CheckParams(params[i]);
		statement.params = params[i];
		if (!lanes[i].IsNull()) {
			if (lanes[i].type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("lane must be the name of a lane, or for a list of statements a list of "
				                            "as many names");
			}
			statement.lane = QuackapiUseLane(context, lanes[i]).turn;
		}
		row.statements.push_back(std::move(statement));
	}
	if (!arguments.timeout_ms.IsNull()) {
		row.timeout_ms = arguments.timeout_ms.GetValue<int64_t>();
		if (row.timeout_ms <= 0) {
			throw InvalidInputException("timeout_ms must be > 0");
		}
		// A sum that is past the end of the clock would be in the past.
		row.timeout_ms = std::min<int64_t>(row.timeout_ms, 1000LL * 86400 * 365);
	}
	row.rollback = !arguments.rollback.IsNull() && arguments.rollback.GetValue<bool>();
	row.keep_going = !arguments.keep_going.IsNull() && arguments.keep_going.GetValue<bool>();
	return row;
}

//! Fills in every receipt that is missing with this answer.
void AnswerAll(ExecRow &row, const std::function<QuackapiExecResponse(const ExecStatement &)> &answer) {
	for (auto &statement : row.statements) {
		if (!statement.skip && !statement.done) {
			statement.receipt = ExecReceipt(answer(statement));
			if (statement.started) {
				const std::chrono::duration<double, std::milli> elapsed = steady::now() - statement.began;
				statement.receipt.SetTiming(statement.started_at, elapsed.count());
			}
			statement.done = true;
		}
	}
	row.done = true;
}

//! Whether nothing of the call may run.
bool Refuse(ClientContext &context, ExecCall &call) {
	// An exec route answers 403 while any policy is bound: its SQL cannot be rewritten.
	auto &state = QuackapiState::Get(*context.db);
	const bool denied =
	    !state.Snapshot<QuackapiRowAccessBinding>().empty() || !state.Snapshot<QuackapiMaskingBinding>().empty();
	if (!denied && !call.nesting.AtLimit()) {
		return false;
	}
	for (auto &row : call.rows) {
		AnswerAll(row, [&](const ExecStatement &) {
			return denied ? QuackapiExecPolicyDeniedResponse() : ExecTooDeepResponse(call);
		});
	}
	return true;
}

Value RowValue(const ExecRow &row) {
	auto receipt = [](const ExecStatement &statement) {
		return statement.skip ? Value(QuackapiReceiptType()) : QuackapiReceiptValue(statement.receipt);
	};
	if (!row.is_list) {
		return row.skip ? Value(QuackapiReceiptType()) : receipt(row.statements[0]);
	}
	if (row.skip) {
		return Value(LogicalType::LIST(QuackapiReceiptType()));
	}
	vector<Value> receipts;
	for (auto &statement : row.statements) {
		receipts.push_back(receipt(statement));
	}
	return Value::LIST(QuackapiReceiptType(), std::move(receipts));
}

//===--------------------------------------------------------------------===//
// The scalar form
//===--------------------------------------------------------------------===//

//! Runs the rows of one call on DuckDB's workers and waits for them. This thread hands out the turns of the lanes, so
//! no worker waits for one.
class ExecRunner {
public:
	ExecRunner(ClientContext &context, std::shared_ptr<ExecCall> call_p, std::shared_ptr<NativeSqlCallLease> lease_p)
	    : context(context), call(std::move(call_p)), lease(std::move(lease_p)),
	      max_threads(QuackapiNonNegativeSetting(context, "quackapi_selfdispatch_max_threads", 256)) {
	}

	void Run() {
		vector<idx_t> rows;
		bool any_lane = false;
		for (idx_t i = 0; i < call->rows.size(); i++) {
			auto &row = call->rows[i];
			if (row.skip || row.done) {
				continue;
			}
			rows.push_back(i);
			for (auto &statement : row.statements) {
				any_lane = any_lane || statement.lane;
			}
		}
		if (rows.empty()) {
			return;
		}
		auto &scheduler = TaskScheduler::GetScheduler(context);
		// What is in a lane mostly waits for somebody else, so it runs on the threads that DuckDB has for waiting.
		const auto pool = any_lane ? TaskSchedulerType::ASYNC : TaskSchedulerType::REGULAR;
		const auto threads =
		    NumericCast<idx_t>(any_lane ? scheduler.NumberOfAsyncThreads() : scheduler.NumberOfThreads());
		// A nested scalar bridge participates inline rather than waiting for another
		// task in the same bounded pool. Native table operators yield instead.
		if (in_native_exec_task || max_threads == 0 || (any_lane ? threads == 0 : threads <= 1)) {
			RunHere(rows);
			return;
		}
		most_tasks = threads;
		call->executor = make_uniq<TaskExecutor>(scheduler, pool);
		context.registered_state->GetOrCreate<ExecAbandonedRows>("quackapi_exec_abandoned_rows")->Add(call);
		if (any_lane) {
			for (auto i : rows) {
				// A list takes its turns one by one, while it runs.
				line.Add(i, call->rows[i].is_list ? nullptr : call->rows[i].statements[0].lane);
			}
			Admit();
		} else {
			// Every row may start, so each task goes on to the next one.
			const auto wanted = ReserveExecTasks(MinValue<idx_t>(MAX_TASKS, rows.size()), max_threads);
			if (wanted > 0) {
				call->ready.assign(rows.begin(), rows.end());
			}
			const bool one_idles = wanted > 1 && wanted >= threads - 1 && !QuackapiAskedForQuery(context);
			for (idx_t i = 0; i < wanted; i++) {
				if (i > 0 || !one_idles || !StandIn()) {
					AddTask(wanted - i);
				}
			}
		}
		if (tasks == 0 && look_again == quackapi_time_t::max()) {
			// The process has as many tasks as it may have.
			line.TakeRest();
			RunHere(rows);
			return;
		}
		Wait();
	}

private:
	void CheckInterrupt() {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	}

	void RunHere(const vector<idx_t> &rows) {
		for (auto i : rows) {
			CheckInterrupt();
			RunExecRow(*call, i, context);
		}
		CheckInterrupt();
	}

	//! The thread that asked for the query takes tasks of its own query only. When another one evaluates this call, it
	//! idles meanwhile, and one statement less than DuckDB has threads would run. The threads that DuckDB has for
	//! waiting must stay free for what the statements read from elsewhere, so this takes a thread of its own.
	//! False when there is no thread to be had.
	bool StandIn() {
		try {
			call->stand_in = std::thread([call = call, lease = lease]() mutable {
				auto &executor = *call->executor;
				ExecExecutorTask task(executor, std::move(call), std::move(lease));
				try {
					while (task.ExecuteTaskStep() == TaskExecutionResult::TASK_NOT_FINISHED) {
					}
				} catch (...) { // NOLINT: the caller runs a row that is not done
				}
			});
		} catch (const std::exception &) {
			return false;
		}
		tasks++;
		return true;
	}

	//! Makes a task, for which there is a reservation. Gives back `reserved` of them if it cannot.
	void AddTask(idx_t reserved) {
		unique_ptr<ExecExecutorTask> task;
		try {
			task = make_uniq<ExecExecutorTask>(*call->executor, call, lease);
		} catch (...) {
			exec_tasks_running -= NumericCast<int64_t>(reserved);
			throw;
		}
		tasks++;
		// DuckDB retires a task that it cannot take. Its row runs on this thread in the end.
		call->executor->ScheduleTask(std::move(task));
	}

	//! Makes a task for each row that may start.
	void Admit() {
		look_again = quackapi_time_t::max();
		while (!line.Empty()) {
			idx_t done;
			{
				std::lock_guard<std::mutex> guard(call->mutex);
				done = call->tasks_done;
			}
			if (tasks - done >= most_tasks || ReserveExecTasks(1, max_threads) == 0) {
				return;
			}
			idx_t row;
			QuackapiLaneTurn turn;
			if (!line.Next(row, turn, look_again)) {
				exec_tasks_running--;
				return;
			}
			call->rows[row].turn = std::move(turn);
			{
				std::lock_guard<std::mutex> guard(call->mutex);
				if (call->cancelled) {
					call->rows[row].turn.NotUsed();
					exec_tasks_running--;
					return;
				}
				call->ready.push_back(row);
			}
			AddTask(1);
		}
	}

	//! When the last of the rows that run now has to be done. Expects the lock.
	quackapi_time_t LastDeadline() const {
		auto last = quackapi_time_t::min();
		for (auto &row : call->rows) {
			if (!row.skip && !row.done) {
				if (row.deadline != quackapi_time_t::min()) {
					last = std::max(last, row.deadline);
					continue;
				}
				// No task has taken it yet. Its own time begins when one does.
				const bool own_time =
				    row.timeout_ms > 0 || std::any_of(row.statements.begin(), row.statements.end(),
				                                      [](const ExecStatement &entry) { return !!entry.lane; });
				last = std::max(last, own_time ? call->caller_deadline : call->deadline);
			}
		}
		return last;
	}

	void Wait() {
		// This thread cannot watch for an interrupt while it participates below.
		QuackapiCancellationGuard interrupted(context, [&]() { AbandonExecCall(*call); });
		auto progress = steady::now();
		idx_t seen_started = 0;
		while (true) {
			if (context.IsInterrupted()) {
				AbandonExecCall(*call);
				throw InterruptException();
			}
			const auto now = steady::now();
			if (now < call->caller_deadline) {
				Admit();
			}
			std::unique_lock<std::mutex> guard(call->mutex);
			if (call->tasks_done == tasks && (line.Empty() || now >= call->caller_deadline)) {
				break;
			}
			const auto last = line.Empty() ? LastDeadline() : call->caller_deadline;
			if (now >= last) {
				guard.unlock();
				AbandonExecCall(*call);
				return;
			}
			const idx_t started = call->tasks_started;
			if (started != seen_started || started == tasks) {
				seen_started = started;
				progress = now;
			}
			call->finished.wait_until(guard, std::min({last, look_again, now + std::chrono::milliseconds(10)}));
			if (call->tasks_started == 0 || steady::now() - progress > std::chrono::milliseconds(100)) {
				// Every worker can be inside a scalar compatibility callback.
				// Participate in our producer rather than waiting for unavailable workers.
				guard.unlock();
				call->executor->WorkOnTasks();
				progress = steady::now();
			}
		}
		call->executor->WorkOnTasks();
		if (steady::now() >= call->caller_deadline) {
			return;
		}
		for (idx_t i = 0; i < call->rows.size(); i++) {
			if (!call->rows[i].skip && !call->rows[i].done) {
				RunExecRow(*call, i, context);
			}
		}
	}

	ClientContext &context;
	std::shared_ptr<ExecCall> call;
	std::shared_ptr<NativeSqlCallLease> lease;
	const int64_t max_threads;
	QuackapiLaneLine line;
	//! Tasks that were made, and how many may be there at once.
	idx_t tasks = 0;
	idx_t most_tasks = 0;
	quackapi_time_t look_again = quackapi_time_t::max();
};

//! Scalar compatibility adapter over resumable native query tasks. DuckDB owns their workers. Interrupts stop
//! admission and every running connection. The caller returns promptly while its connection retains and drains any
//! unfinished native tasks.
template <bool IS_LIST>
void ExecScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	const auto count = args.size();
	result.SetVectorType(VectorType::FLAT_VECTOR);

	auto lease = std::make_shared<NativeSqlCallLease>();
	lease->Acquire(context.db);
	auto call = NewExecCall(context, count);
	for (idx_t i = 0; i < count; i++) {
		ExecArguments arguments;
		arguments.sql = args.data[0].GetValue(i);
		arguments.params = args.data[1].GetValue(i);
		arguments.timeout_ms = args.data[2].GetValue(i);
		arguments.lane = args.data[3].GetValue(i);
		arguments.rollback = args.data[4].GetValue(i);
		if (IS_LIST) {
			arguments.keep_going = args.data[5].GetValue(i);
		}
		call->rows[i] = ReadRow(context, *call, arguments);
	}
	if (!Refuse(context, *call)) {
		ExecRunner(context, call, lease).Run();
		context.BlockingInterruptCheck();
	}

	std::lock_guard<std::mutex> guard(call->mutex);
	for (idx_t i = 0; i < count; i++) {
		auto &row = call->rows[i];
		bool first = true;
		AnswerAll(row, [&](const ExecStatement &statement) {
			if (first && statement.lane && !statement.started) {
				first = false;
				return ExecNotStartedResponse(statement.lane->Limits().name);
			}
			if (!first) {
				return ExecDetailResponse(424, "Not run: an earlier statement failed");
			}
			first = false;
			return QuackapiExecTimeoutResponse();
		});
		result.SetValue(i, RowValue(row));
	}
}

//===--------------------------------------------------------------------===//
// The table form
//===--------------------------------------------------------------------===//

struct ExecTableBindData : public TableFunctionData {
	ExecArguments arguments;
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ExecTableBindData>(*this);
	}
};

struct ExecTableState : public GlobalTableFunctionState {
	std::shared_ptr<ExecCall> call;
	unique_ptr<ExecOperation> operation;
	bool ready = false;
	idx_t offset = 0;
};

unique_ptr<FunctionData> ExecTableBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       vector<Identifier> &names) {
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("quackapi_selfdispatch table argument must be non-NULL");
	}
	auto option = [&](const char *name) {
		auto entry = input.named_parameters.find(name);
		return entry == input.named_parameters.end() ? Value() : entry->second;
	};
	auto bind = make_uniq<ExecTableBindData>();
	bind->arguments = {input.inputs[0], option("params"),   option("timeout_ms"),
	                   option("lane"),  option("rollback"), option("keep_going")};
	const auto receipt = QuackapiReceiptType();
	for (auto &child : StructType::GetChildTypes(receipt)) {
		names.push_back(child.first);
		types.push_back(child.second);
	}
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> ExecTableInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ExecTableBindData>();
	auto state = make_uniq<ExecTableState>();
	state->call = NewExecCall(context, 1);
	state->call->rows[0] = ReadRow(context, *state->call, bind.arguments);
	state->ready = Refuse(context, *state->call);
	if (!state->ready) {
		state->operation = make_uniq<ExecOperation>(*state->call, 0, &context);
	}
	return std::move(state);
}

//! Releases the pipeline while the SQL runs. One row for each receipt.
void ExecTable(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	context.BlockingInterruptCheck();
	auto &state = input.global_state->Cast<ExecTableState>();
	// A resumed scan arrives only after the previously scheduled step finished.
	while (!state.ready) {
		vector<unique_ptr<AsyncTask>> tasks;
		tasks.push_back(make_uniq<CallbackAsyncTask>([&state]() { state.ready = state.operation->Step(); }));
		auto pending = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
		if (input.HandleBlocked(pending)) {
			return;
		}
	}
	context.BlockingInterruptCheck();
	state.operation.reset();
	auto &statements = state.call->rows[0].statements;
	idx_t count = 0;
	for (; state.offset < statements.size() && count < STANDARD_VECTOR_SIZE; state.offset++) {
		auto &statement = statements[state.offset];
		auto value = statement.skip ? Value(QuackapiReceiptType()) : QuackapiReceiptValue(statement.receipt);
		for (idx_t column = 0; column < output.ColumnCount(); column++) {
			output.data[column].SetValue(count, statement.skip ? Value(output.data[column].GetType())
			                                                   : StructValue::GetChildren(value)[column]);
		}
		count++;
	}
	output.SetChildCardinality(count);
	input.async_result = count == 0 ? AsyncResultType::FINISHED : AsyncResultType::HAVE_MORE_OUTPUT;
}

//===--------------------------------------------------------------------===//
// receipt::JSON
//===--------------------------------------------------------------------===//

//! Two casts, one after the other.
struct CastInSteps : public BoundCastData {
	CastInSteps(LogicalType between_p, BoundCastInfo first_p, BoundCastInfo second_p)
	    : between(std::move(between_p)), first(std::move(first_p)), second(std::move(second_p)) {
	}
	LogicalType between;
	BoundCastInfo first;
	BoundCastInfo second;
	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<CastInSteps>(between, first.Copy(), second.Copy());
	}
};

struct CastInStepsState : public FunctionLocalState {
	unique_ptr<FunctionLocalState> first;
	unique_ptr<FunctionLocalState> second;
};

unique_ptr<FunctionLocalState> InitCastInSteps(CastLocalStateParameters &parameters) {
	auto &steps = parameters.cast_data->Cast<CastInSteps>();
	auto state = make_uniq<CastInStepsState>();
	CastLocalStateParameters first(parameters, steps.first.GetCastData());
	state->first = steps.first.InitLocalState(first);
	CastLocalStateParameters second(parameters, steps.second.GetCastData());
	state->second = steps.second.InitLocalState(second);
	return std::move(state);
}

bool RunCastInSteps(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &steps = parameters.cast_data->Cast<CastInSteps>();
	auto &state = parameters.local_state->Cast<CastInStepsState>();
	Vector between(steps.between, count);
	CastParameters first(parameters, steps.first.GetCastData(), state.first.get());
	const bool all = steps.first.Cast(source, between, count, first);
	CastParameters second(parameters, steps.second.GetCastData(), state.second.get());
	return steps.second.Cast(between, result, count, second) && all;
}

//! DuckDB's own cast to JSON ends the database when it meets a TYPE, as in the `columns` of a receipt.
BoundCastInfo BindReceiptToJson(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	auto between = QuackapiTypesAsText(source);
	auto first = input.GetCastFunction(source, between);
	auto second = input.GetCastFunction(between, target);
	return BoundCastInfo(RunCastInSteps, make_uniq<CastInSteps>(between, std::move(first), std::move(second)),
	                     InitCastInSteps);
}

} // namespace

void RegisterQuackapiSelfdispatch(ExtensionLoader &loader) {
	const auto receipt = QuackapiReceiptType();
	const auto &fields = StructType::GetChildTypes(receipt);
	const auto columns =
	    std::find_if(fields.begin(), fields.end(), [](const std::pair<Identifier, LogicalType> &field) {
		    return field.first == Identifier("columns");
	    });
	for (auto &type : {receipt, LogicalType::LIST(receipt), columns->second}) {
		loader.RegisterCastFunction(type, LogicalType::JSON(), BindReceiptToJson);
	}

	const auto texts = LogicalType::LIST(LogicalType::VARCHAR);
	ScalarFunctionSet scalars("quackapi_selfdispatch");
	for (const bool is_list : {false, true}) {
		ScalarFunction function(scalars.name, {is_list ? texts : LogicalType::VARCHAR},
		                        is_list ? LogicalType::LIST(QuackapiReceiptType()) : QuackapiReceiptType(),
		                        is_list ? ExecScalar<true> : ExecScalar<false>);
		function.SetVolatile();
		function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		function.SetModifiedDatabasesCallback(QuackapiWritesElsewhere);
		auto &signature = function.GetSignature();
		signature.AddKeywordOnly("params", LogicalType::ANY, Value());
		signature.AddKeywordOnly("timeout_ms", LogicalType::BIGINT, Value(LogicalType::BIGINT));
		signature.AddKeywordOnly("lane", is_list ? LogicalType::ANY : LogicalType::VARCHAR,
		                         is_list ? Value() : Value(LogicalType::VARCHAR));
		signature.AddKeywordOnly("rollback", LogicalType::BOOLEAN, Value::BOOLEAN(false));
		if (is_list) {
			signature.AddKeywordOnly("keep_going", LogicalType::BOOLEAN, Value::BOOLEAN(false));
		}
		scalars.AddFunction(function);
	}
	RegisterFallible(loader, scalars);

	TableFunctionSet tables("quackapi_selfdispatch");
	for (const bool is_list : {false, true}) {
		TableFunction function("quackapi_selfdispatch", {is_list ? texts : LogicalType::VARCHAR}, ExecTable,
		                       ExecTableBind, ExecTableInit);
		AddNamedParameter(function, "params", LogicalType::ANY);
		AddNamedParameter(function, "timeout_ms", LogicalType::BIGINT);
		AddNamedParameter(function, "lane", is_list ? LogicalType::ANY : LogicalType::VARCHAR);
		AddNamedParameter(function, "rollback", LogicalType::BOOLEAN);
		if (is_list) {
			AddNamedParameter(function, "keep_going", LogicalType::BOOLEAN);
		}
		tables.AddFunction(function);
	}
	QuackapiRegister(loader, tables);
}

} // namespace duckdb
