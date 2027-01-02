#pragma once

#include "duckdb/common/limits.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"

#include <chrono>
#include <functional>
#include <mutex>

namespace duckdb {

//! What an identity provider publishes at one address, such as its keys, fetched again when it is due. One request
//! asks the provider while the others carry on with what there is, and a failure keeps that. Times are in seconds.
template <class DOCUMENT>
class QuackapiProviderDocument {
public:
	//! Fills in a new document. Returns an error, or "".
	using fetch_t = std::function<string(DOCUMENT &document)>;

	//! The document, fetched first when it is `refresh` old. Null when there is none that is less than `usable` old.
	shared_ptr<DOCUMENT> Current(int64_t refresh, int64_t usable, const fetch_t &fetch) {
		auto known = Known(usable);
		if (known && !Due(refresh)) {
			return known;
		}
		std::unique_lock<std::mutex> fetching(fetch_lock, std::try_to_lock);
		if (!fetching.owns_lock()) {
			if (known || SinceAttempt() != NEVER) {
				// Without a document the provider did not answer before. Requests that all waited for it to fail again
				// would take every worker from the routes that don't need it.
				return known;
			}
			fetching.lock();
		}
		if (Due(refresh) && SinceAttempt() >= MinValue(RETRY, refresh)) {
			Fetch(fetch);
		}
		return Known(usable);
	}

	//! For something that `seen` lacks: a newer document, asked for at most every `pause`. Null when it is too soon to
	//! ask again, or that failed; `busy` when another request is asking now.
	shared_ptr<DOCUMENT> Newer(const shared_ptr<DOCUMENT> &seen, int64_t usable, int64_t pause, const fetch_t &fetch,
	                           bool &busy) {
		std::unique_lock<std::mutex> fetching(fetch_lock, std::try_to_lock);
		busy = !fetching.owns_lock();
		if (busy) {
			return nullptr;
		}
		auto known = Known(usable);
		if (known != seen) {
			return known;
		}
		return SinceAttempt() >= pause && Fetch(fetch) ? Known(usable) : nullptr;
	}

	//! The latest document, however old.
	shared_ptr<DOCUMENT> Latest() {
		return Known(NEVER);
	}
	//! Why the latest fetch failed; empty after a successful one.
	string Error() {
		std::lock_guard<std::mutex> guard(state_lock);
		return error;
	}

private:
	using steady = std::chrono::steady_clock;
	static constexpr int64_t NEVER = NumericLimits<int64_t>::Maximum();
	//! A failed fetch is tried again no sooner than this.
	static constexpr int64_t RETRY = 5;

	static int64_t Since(steady::time_point then) {
		return std::chrono::duration_cast<std::chrono::seconds>(steady::now() - then).count();
	}
	shared_ptr<DOCUMENT> Known(int64_t usable) {
		std::lock_guard<std::mutex> guard(state_lock);
		return document && Since(fetched_at) < usable ? document : nullptr;
	}
	bool Due(int64_t refresh) {
		std::lock_guard<std::mutex> guard(state_lock);
		return !document || Since(fetched_at) >= refresh;
	}
	int64_t SinceAttempt() {
		std::lock_guard<std::mutex> guard(state_lock);
		return attempted ? Since(attempted_at) : NEVER;
	}
	//! Call with fetch_lock held.
	bool Fetch(const fetch_t &fetch) {
		auto fetched = make_shared_ptr<DOCUMENT>();
		auto failure = fetch(*fetched);
		std::lock_guard<std::mutex> guard(state_lock);
		attempted = true;
		attempted_at = steady::now();
		error = std::move(failure);
		if (!error.empty()) {
			return false;
		}
		fetched_at = attempted_at;
		document = std::move(fetched);
		return true;
	}

	std::mutex fetch_lock;
	//! Guards everything below; never held during a fetch.
	std::mutex state_lock;
	shared_ptr<DOCUMENT> document;
	steady::time_point fetched_at;
	bool attempted = false;
	steady::time_point attempted_at;
	string error;
};

} // namespace duckdb
