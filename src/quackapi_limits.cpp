#include "quackapi_limits.hpp"
#include "quackapi_row_stream.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include <algorithm>

namespace duckdb {
using QuackapiClock = std::chrono::steady_clock;

static thread_local QuackapiClock::time_point current_deadline = QuackapiClock::time_point::max();

//! Per-connection deadline and serving budgets. Read from any thread a query runs on.
struct QuackapiContextBudget : public ClientContextState {
	std::atomic<QuackapiClock::rep> deadline {QuackapiClock::time_point::max().time_since_epoch().count()};
	std::atomic<int64_t> query_timeout_ms {0};
	std::atomic<int64_t> max_response_bytes {0};
	std::atomic<int64_t> nesting_depth {0};
	std::atomic<int64_t> nesting_max_depth {0};
	void QueryBegin(ClientContext &context) override {
		auto absolute = deadline.load();
		if (absolute == QuackapiClock::time_point::max().time_since_epoch().count()) {
			return;
		}
		if (QuackapiRunsRowStream(context)) {
			// This deadline is the first piece's. DuckDB would hold the whole query to it.
			return;
		}
		// BeginQueryInternal has already installed max_execution_time. Tighten it
		// to the whole request's absolute deadline, including preceding statements.
		// Round up so native checks cannot expire before the receipt's deadline.
		auto millis =
		    std::chrono::duration_cast<std::chrono::milliseconds>(QuackapiClock::duration(absolute)).count() + 1;
		auto native_deadline = NumericCast<idx_t>(MaxValue<int64_t>(0, millis));
		if (!context.query_deadline.IsValid() || native_deadline < context.query_deadline.GetIndex()) {
			context.query_deadline = native_deadline;
		}
	}
};

static const char *const QUACKAPI_BUDGET_KEY = "quackapi_request_budget";

static shared_ptr<QuackapiContextBudget> BudgetOf(ClientContext &context) {
	return context.registered_state->Get<QuackapiContextBudget>(QUACKAPI_BUDGET_KEY);
}

static shared_ptr<QuackapiContextBudget> BudgetFor(Connection &connection) {
	return connection.context->registered_state->GetOrCreate<QuackapiContextBudget>(QUACKAPI_BUDGET_KEY);
}

struct QuackapiDeadlineState {
	std::mutex mutex;
	Connection *connection;
	ClientContext *parent = nullptr;
	QuackapiClock::time_point deadline;
	std::atomic<bool> expired {false};
	std::atomic<bool> disconnected {false};
	std::function<bool()> disconnect_probe;
	shared_ptr<QuackapiContextBudget> budget;
	QuackapiClock::rep budget_previous = 0;
};

struct QuackapiCancellationState {
	std::mutex mutex;
	ClientContext *context = nullptr;
	std::function<void()> action;
};

//! Calls TURN() every 5 ms, and forgets the states that have ended.
template <class STATE>
class Watchdog {
public:
	explicit Watchdog(void (*turn_p)(STATE &)) : turn(turn_p) {
		std::thread([this]() { Run(); }).detach();
	}
	void Add(const std::shared_ptr<STATE> &state) {
		std::lock_guard<std::mutex> guard(mutex);
		// No wake-up: Run() looks every 5 ms anyway, and one per request costs a context switch.
		states.push_back(state);
		if (states.size() == 1) {
			wake.notify_one();
		}
	}

private:
	void Run() {
		std::vector<std::shared_ptr<STATE>> live;
		for (;;) {
			{
				std::unique_lock<std::mutex> guard(mutex);
				wake.wait(guard, [&]() { return !states.empty(); });
				size_t kept = 0;
				for (auto &item : states) {
					if (auto state = item.lock()) {
						live.push_back(std::move(state));
						states[kept++] = item;
					}
				}
				states.resize(kept);
			}
			// Not under the lock, which every request takes: a turn may have to wait.
			for (auto &state : live) {
				std::lock_guard<std::mutex> guard(state->mutex);
				turn(*state);
			}
			live.clear();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}

	void (*const turn)(STATE &);
	std::mutex mutex;
	std::condition_variable wake;
	std::vector<std::weak_ptr<STATE>> states;
};

static void EnforceDeadline(QuackapiDeadlineState &state) {
	if (!state.connection) {
		return;
	}
	if (QuackapiClock::now() >= state.deadline) {
		state.expired = true;
		state.connection->Interrupt();
	} else if (state.disconnected || (state.disconnect_probe && state.disconnect_probe())) {
		state.disconnected = true;
		state.connection->Interrupt();
	} else if (state.parent && state.parent->IsInterrupted()) {
		state.connection->Interrupt();
	}
}

//! Again on every turn: a client that is stopped before it has a connection still makes one.
static void PassOnInterrupt(QuackapiCancellationState &state) {
	if (state.context && state.action && state.context->IsInterrupted()) {
		try {
			state.action();
		} catch (...) {
			// Never let an exception from a transport callback end the thread.
		}
	}
}

// Neither is ever destroyed: a server that nobody stopped still answers requests while a process exits.
static Watchdog<QuackapiDeadlineState> &Deadlines() {
	static auto &watchdog = *new Watchdog<QuackapiDeadlineState>(EnforceDeadline);
	return watchdog;
}

//! Apart from the deadlines, because stopping a client waits while that client is still connecting.
static Watchdog<QuackapiCancellationState> &Cancellations() {
	static auto &watchdog = *new Watchdog<QuackapiCancellationState>(PassOnInterrupt);
	return watchdog;
}

QuackapiCancellationGuard::QuackapiCancellationGuard(ClientContext &context, std::function<void()> action)
    : state(std::make_shared<QuackapiCancellationState>()) {
	state->context = &context;
	state->action = std::move(action);
	Cancellations().Add(state);
}

QuackapiCancellationGuard::~QuackapiCancellationGuard() {
	std::lock_guard<std::mutex> guard(state->mutex);
	state->context = nullptr;
	state->action = nullptr;
}

QuackapiQueryDeadline::QuackapiQueryDeadline(Connection &connection, int64_t timeout_ms) : previous(current_deadline) {
	Start(connection, std::min(previous, QuackapiClock::now() + std::chrono::milliseconds(timeout_ms)), nullptr);
}
QuackapiQueryDeadline::QuackapiQueryDeadline(Connection &connection, QuackapiClock::time_point deadline,
                                             ClientContext *parent, bool thread_affine_p)
    : previous(current_deadline), thread_affine(thread_affine_p) {
	Start(connection, deadline, parent);
}
void QuackapiQueryDeadline::Start(Connection &connection, QuackapiClock::time_point deadline, ClientContext *parent) {
	state = std::make_shared<QuackapiDeadlineState>();
	state->connection = &connection;
	state->parent = parent;
	state->deadline = deadline;
	state->budget = BudgetFor(connection);
	// First, because it throws when the system has no thread for the watchdog. This guard is then never destroyed,
	// and the thread must not be left with its deadline.
	Deadlines().Add(state);
	state->budget_previous = state->budget->deadline.exchange(deadline.time_since_epoch().count());
	if (thread_affine) {
		current_deadline = state->deadline;
	}
}
QuackapiQueryDeadline::~QuackapiQueryDeadline() {
	{
		std::lock_guard<std::mutex> guard(state->mutex);
		state->connection = nullptr;
		state->parent = nullptr;
		state->disconnect_probe = nullptr;
	}
	// Restore only if no later guard on this connection replaced the deadline.
	auto ours = state->deadline.time_since_epoch().count();
	state->budget->deadline.compare_exchange_strong(ours, state->budget_previous);
	if (thread_affine) {
		current_deadline = previous;
	}
}
bool QuackapiQueryDeadline::Expired() const {
	return state->expired || QuackapiClock::now() >= state->deadline;
}
void QuackapiQueryDeadline::WatchDisconnect(std::function<bool()> probe) {
	std::lock_guard<std::mutex> guard(state->mutex);
	state->disconnect_probe = std::move(probe);
}
bool QuackapiQueryDeadline::Disconnected() const {
	return state->disconnected;
}
bool QuackapiCancelQuery(QuackapiDeadlineState &state) {
	std::lock_guard<std::mutex> guard(state.mutex);
	if (!state.connection) {
		return false;
	}
	// The watchdog repeats the interrupt, so it also stops a statement that has not started yet.
	state.disconnected = true;
	state.connection->Interrupt();
	return true;
}
QuackapiClock::time_point QuackapiCurrentDeadline() {
	return current_deadline;
}
void QuackapiSetCurrentDeadline(QuackapiClock::time_point deadline) {
	current_deadline = deadline;
}
int64_t QuackapiRemainingTimeoutMillis(int64_t fallback_ms) {
	if (current_deadline == QuackapiClock::time_point::max()) {
		return fallback_ms;
	}
	// Rounded up. A wait that ends in the last millisecond before the deadline looks like a service that failed, and
	// the handler then answers 200 in the time that is left.
	auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(current_deadline - QuackapiClock::now());
	return std::max<int64_t>(1, std::min<int64_t>(fallback_ms, remaining.count() + 1));
}
QuackapiClock::time_point QuackapiContextDeadline(ClientContext &context) {
	auto deadline = current_deadline;
	auto budget = BudgetOf(context);
	if (budget) {
		deadline = std::min(deadline, QuackapiClock::time_point(QuackapiClock::duration(budget->deadline.load())));
	}
	if (context.query_deadline.IsValid()) {
		// Native max_execution_time is a deadline, not an interrupt flag. Carry
		// it into nested connections and outbound I/O before a scalar can block
		// the caller's next native interrupt check. Compare in milliseconds first
		// so an extremely distant native deadline cannot overflow clock duration.
		auto deadline_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline.time_since_epoch()).count();
		if (deadline_ms >= 0 && context.query_deadline.GetIndex() <= NumericCast<idx_t>(deadline_ms)) {
			deadline = QuackapiClock::time_point(std::chrono::duration_cast<QuackapiClock::duration>(
			    std::chrono::milliseconds(NumericCast<int64_t>(context.query_deadline.GetIndex()))));
		}
	}
	return deadline;
}
void QuackapiSetServingBudget(Connection &connection, int64_t query_timeout_ms, int64_t max_response_bytes) {
	auto budget = BudgetFor(connection);
	budget->query_timeout_ms = query_timeout_ms;
	budget->max_response_bytes = max_response_bytes;
}
bool QuackapiGetServingBudget(ClientContext &context, int64_t &query_timeout_ms, int64_t &max_response_bytes) {
	auto budget = BudgetOf(context);
	if (!budget || budget->query_timeout_ms <= 0) {
		return false;
	}
	query_timeout_ms = budget->query_timeout_ms;
	max_response_bytes = budget->max_response_bytes;
	return true;
}
void QuackapiSetNesting(Connection &connection, const QuackapiNesting &nesting) {
	auto budget = BudgetFor(connection);
	budget->nesting_depth = nesting.depth;
	budget->nesting_max_depth = nesting.max_depth;
}
QuackapiNesting QuackapiGetNesting(ClientContext &context) {
	QuackapiNesting nesting;
	auto budget = BudgetOf(context);
	if (budget && budget->nesting_depth > 0) {
		nesting.depth = budget->nesting_depth;
		nesting.max_depth = budget->nesting_max_depth;
		return nesting;
	}
	Value setting;
	nesting.max_depth = 32;
	if (context.TryGetCurrentSetting("quackapi_max_nesting_depth", setting) && !setting.IsNull()) {
		nesting.max_depth = setting.GetValue<int64_t>();
	}
	if (nesting.max_depth <= 0) {
		throw InvalidInputException("quackapi_max_nesting_depth must be > 0");
	}
	return nesting;
}
} // namespace duckdb
