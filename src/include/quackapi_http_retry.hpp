#pragma once

#include <chrono>
#include <cstdint>

#include "quackapi_http_fetch.hpp"

namespace duckdb {

//! Whether sending the request twice has the same effect as sending it once: the method says so, or an Idempotency-Key
//! lets the other server drop the repeat.
bool QuackapiMayRepeat(const QuackapiHttpRequest &request);

//! Counts the tries of one request.
class QuackapiRetries {
public:
	//! No try starts after `deadline`.
	QuackapiRetries(const QuackapiHttpRequest &request, std::chrono::steady_clock::time_point deadline);

	//! How long to wait before the next try, or -1 when `answer` is the one to return: it is not a passing failure, no
	//! try is left, or the wait that it asks for would pass the deadline.
	int64_t PauseMs(const QuackapiHttpFetchResult &answer);

private:
	int64_t left;
	int64_t next_ms;
	std::chrono::steady_clock::time_point deadline;
};

//! Waits, and throws as soon as the query is interrupted.
void QuackapiPause(ClientContext &context, int64_t milliseconds);

} // namespace duckdb
