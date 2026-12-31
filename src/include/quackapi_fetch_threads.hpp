#pragma once

#include "duckdb/common/common.hpp"

#include <functional>
#include <memory>

namespace duckdb {

//! Threads that wait for the answers of other servers, shared by all requests. They start when there is work and end
//! when there was none for a while. DuckDB's own (async_threads) are 16 for everything, also for reading files.
//!
//! No call can starve another: one gets at most 64 threads, all together 512, and the last 64 of those only go to calls
//! that have none. Work is handed out in turns, one piece from each call.

//! Runs work(0) to work(count - 1), and returns when all of them have ended. The calling thread takes part, so this
//! always gets on. `work` must not throw.
void QuackapiFetchAtOnce(idx_t count, const std::function<void(idx_t)> &work);

//! One piece of work while the caller does something else.
class QuackapiFetchInBackground {
public:
	~QuackapiFetchInBackground() {
		Wait();
	}
	//! Once at most. `work` must not throw. False when the system gives no thread: the caller has to do the work.
	bool Start(std::function<void()> work);
	//! Until the work has ended.
	void Wait();

private:
	struct Shared;
	std::shared_ptr<Shared> shared;
};

} // namespace duckdb
