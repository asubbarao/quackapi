#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "duckdb/common/error_data.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/interrupt.hpp"

namespace duckdb {

//! A table function that waits, on a thread of its own. The scan is parked until there is something to read. Waiting
//! inside the function would take a DuckDB thread from all other queries, and a whole core as well: the thread that
//! asked for the result looks for work without a pause for as long as a task runs (QueryResult::CompleteInternal).
class QuackapiBackgroundScan : public GlobalTableFunctionState {
public:
	~QuackapiBackgroundScan() override {
		D_ASSERT(!thread.joinable());
	}

	//! True when there are results or the work has ended. False when the scan has to return and will be called
	//! again.
	bool Ready(ClientContext &context, TableFunctionInput &input) {
		std::unique_lock<std::mutex> guard(mutex);
		if (!HasResults() && !ended) {
			if (input.interrupt_state && input.results_execution_mode == AsyncResultsExecutionMode::TASK_EXECUTOR) {
				waiting = make_uniq<InterruptState>(*input.interrupt_state);
				input.async_result = AsyncResultType::BLOCKED;
				return false;
			}
			changed.wait(guard, [&]() { return HasResults() || ended; });
		}
		guard.unlock();
		context.BlockingInterruptCheck();
		if (failure.HasError()) {
			failure.Throw();
		}
		return true;
	}

protected:
	template <class WORK>
	void Start(WORK work) {
		thread = std::thread([this, work]() {
			ErrorData error;
			try {
				work();
			} catch (std::exception &ex) {
				error = ErrorData(ex);
			}
			// `this->`, because MSVC takes `guard(mutex)` in a template for a function with a duckdb::mutex.
			std::unique_lock<std::mutex> guard(this->mutex);
			failure = std::move(error);
			ended = true;
			Notify(guard);
		});
	}
	//! For destructors: what the thread uses belongs to the subclass.
	void Stop() {
		abandoned = true;
		if (thread.joinable()) {
			thread.join();
		}
	}
	//! Lets the scan go on. Lets go of the lock.
	void Notify(std::unique_lock<std::mutex> &guard) {
		auto scan = std::move(waiting);
		changed.notify_all();
		guard.unlock();
		if (scan) {
			scan->Callback();
		}
	}
	virtual bool HasResults() const {
		return false;
	}

	std::mutex mutex;
	std::atomic<bool> abandoned {false};

private:
	std::condition_variable changed;
	unique_ptr<InterruptState> waiting;
	bool ended = false;
	//! Set before `ended`, and not changed after.
	ErrorData failure;
	std::thread thread;
};

} // namespace duckdb
