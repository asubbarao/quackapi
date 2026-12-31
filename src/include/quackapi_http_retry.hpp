#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

#include "quackapi_http_fetch.hpp"
#include "quackapi_lane.hpp"

namespace duckdb {

//! Whether sending the request twice has the same effect as sending it once: the method says so, or an Idempotency-Key
//! lets the other server drop the repeat.
bool QuackapiMayRepeat(const QuackapiHttpRequest &request);

//! Decides whether a request is sent again, and waits until it may be. With `retries`, that is how often, after a
//! connection that failed, a 429, 502, 503 or 504. Without, only what the lane's retry_refused says counts: how often
//! after a refusal, which is a 429, or a 503 with Retry-After. The other server did not act on what it refused, so that
//! holds for every method.
class QuackapiRetries {
public:
	//! `lane` is the one that the request runs in, or empty. No try starts after `deadline`.
	QuackapiRetries(const QuackapiHttpRequest &request, std::shared_ptr<QuackapiLaneGate> lane,
	                std::chrono::steady_clock::time_point deadline);

	//! False when `answer` is the one to return, or `stopped` answered true. A lane hears of every refusal, and the
	//! next try counts as one of its starts.
	bool WaitForNext(const QuackapiHttpFetchResult &answer, const std::function<bool()> &stopped);
	//! How often it was sent, once there is an answer to return.
	int32_t Sent() const {
		return sent;
	}

private:
	const int64_t retries;
	const std::shared_ptr<QuackapiLaneGate> lane;
	const std::chrono::steady_clock::time_point deadline;
	int32_t sent = 1;
	int64_t next_ms;
};

} // namespace duckdb
