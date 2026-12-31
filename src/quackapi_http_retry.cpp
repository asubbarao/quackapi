#include "quackapi_http_retry.hpp"

#include <algorithm>
#include <ctime>
#include <thread>

#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/string_util.hpp"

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

QuackapiRetries::QuackapiRetries(const QuackapiHttpRequest &request, std::shared_ptr<QuackapiLaneGate> lane_p,
                                 std::chrono::steady_clock::time_point deadline_p)
    : retries(request.retries), lane(std::move(lane_p)), deadline(deadline_p), next_ms(FIRST_PAUSE_MS) {
}

bool QuackapiRetries::WaitForNext(const QuackapiHttpFetchResult &answer, const std::function<bool()> &stopped) {
	using std::chrono::steady_clock;
	const auto status = static_cast<int>(answer.status);
	const bool answered = answer.request_error.empty();
	const bool says_when = answered && answer.headers.HasHeader("Retry-After");
	const bool refused = answered && (status == 429 || (status == 503 && says_when));
	const bool busy = answered && (status == 429 || (status >= 502 && status <= 504));

	// Clients that failed together must not come back together.
	RandomEngine random;
	auto pause = static_cast<int64_t>(static_cast<double>(next_ms) * (0.5 + 0.5 * random.NextRandom()));
	next_ms = std::min(next_ms * 2, MAX_PAUSE_MS);
	if (busy && says_when) {
		pause += RetryAfterMs(answer.headers.GetHeaderValue("Retry-After"));
	}
	const auto next = steady_clock::now() + std::chrono::milliseconds(pause);
	if (lane && refused) {
		lane->Refused(next);
	}
	const auto allowed = retries >= 0 ? retries : lane && refused ? lane->Limits().retry_refused : 0;
	if (sent > allowed || (!busy && !answer.connection_failed) || next >= deadline) {
		return false;
	}
	while (!stopped()) {
		const auto now = steady_clock::now();
		if (now >= deadline) {
			return false;
		}
		auto look_again = next;
		if (now >= next && (!lane || lane->TryStartAgain(look_again))) {
			sent++;
			return true;
		}
		look_again = std::min(look_again, deadline);
		if (lane) {
			lane->WaitForChange(look_again);
		} else {
			std::this_thread::sleep_until(std::min(look_again, now + std::chrono::milliseconds(10)));
		}
	}
	return false;
}

} // namespace duckdb
