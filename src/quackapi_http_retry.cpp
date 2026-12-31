#include "quackapi_http_retry.hpp"

#include <algorithm>
#include <ctime>
#include <thread>

#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"

#include "httplib.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

constexpr int64_t FIRST_PAUSE_MS = 500;
constexpr int64_t MAX_PAUSE_MS = 30000;
constexpr int64_t DAY_MS = 86400000;

//! What a Retry-After header asks for: seconds, or a date. 0 when it says neither.
int64_t RetryAfterMs(const string &header) {
	const auto text = QuackapiTrim(header);
	if (!text.empty() && text.find_first_not_of("0123456789") == string::npos) {
		return text.size() > 5 ? DAY_MS : std::min<int64_t>(std::stoll(text) * 1000, DAY_MS);
	}
	const auto date = quackapi_httplib::detail::parse_http_date(text);
	if (date == static_cast<time_t>(-1)) {
		return 0;
	}
	return std::min<int64_t>(std::max<int64_t>(static_cast<int64_t>(date - std::time(nullptr)), 0) * 1000, DAY_MS);
}

} // namespace

bool QuackapiMayRepeat(const QuackapiHttpRequest &request) {
	if (request.method != "POST" && request.method != "PATCH") {
		return true;
	}
	return std::any_of(request.headers.begin(), request.headers.end(),
	                   [](const std::pair<const string, string> &header) {
		                   return StringUtil::CIEquals(header.first, "Idempotency-Key") && !header.second.empty();
	                   });
}

QuackapiRetries::QuackapiRetries(const QuackapiHttpRequest &request, std::chrono::steady_clock::time_point deadline_p)
    : left(request.retries), next_ms(FIRST_PAUSE_MS), deadline(deadline_p) {
}

int64_t QuackapiRetries::PauseMs(const QuackapiHttpFetchResult &answer) {
	const auto status = static_cast<int>(answer.status);
	const bool busy = answer.request_error.empty() && (status == 429 || (status >= 502 && status <= 504));
	if (left <= 0 || (!busy && !answer.connection_failed)) {
		return -1;
	}
	left--;
	// Clients that failed together must not come back together.
	RandomEngine random;
	const auto pause =
	    static_cast<int64_t>(static_cast<double>(next_ms) * (0.5 + 0.5 * random.NextRandom())) +
	    (busy && answer.headers.HasHeader("Retry-After") ? RetryAfterMs(answer.headers.GetHeaderValue("Retry-After"))
	                                                     : 0);
	next_ms = std::min(next_ms * 2, MAX_PAUSE_MS);
	const auto now = std::chrono::steady_clock::now();
	return now >= deadline || std::chrono::milliseconds(pause) >= deadline - now ? -1 : pause;
}

void QuackapiPause(ClientContext &context, int64_t milliseconds) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
	while (true) {
		context.BlockingInterruptCheck();
		const auto now = std::chrono::steady_clock::now();
		if (now >= end) {
			return;
		}
		std::this_thread::sleep_for(
		    std::min<std::chrono::steady_clock::duration>(end - now, std::chrono::milliseconds(10)));
	}
}

} // namespace duckdb
