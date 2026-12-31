#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

#include "quackapi_stages.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace duckdb {

class QuackapiQueryDeadline;
struct QuackapiDeadlineState;
struct QuackapiRoute;

//! Where a request is right now. A worker is busy in every one of them.
enum class QuackapiRequestStage : uint8_t {
	READING,  // the request is arriving
	HANDLING, // routing, authentication, body and parameter checks
	QUERY,    // the handler's SQL: planning, running, fetching
	WRITING,  // the response is leaving
	STREAMING // an SSE stream or a WebSocket session
};

//! One request in progress, as quackapi_active_requests() lists it.
struct QuackapiActiveRequest {
	string request_id;
	string method;
	string path;
	string route_name;
	string route_path;
	string client_ip;
	QuackapiRequestStage stage = QuackapiRequestStage::READING;
	double age_ms = 0;
	double stage_ms = 0;
	bool cancelled = false;
	//! False for quackapi_request(), which runs on its caller's thread.
	bool on_worker = true;
};

//! A worker's current request. Its lock is only ever contended by a reader of the live view.
struct QuackapiLiveSlot {
	std::mutex mutex;
	bool active = false;
	QuackapiActiveRequest request;
	std::chrono::steady_clock::time_point started, stage_started;
	std::weak_ptr<QuackapiDeadlineState> query;
	//! Without a query, but the worker looks at `cancelled` while it waits.
	bool polls = false;
};

static constexpr idx_t QUACKAPI_LATENCY_OCTAVES = 28;

//! One route over the last minute, as quackapi_route_stats() lists it.
struct QuackapiRouteStats {
	string route_name;
	string route_path;
	double window_sec = 0;
	idx_t requests = 0;
	idx_t client_errors = 0;
	idx_t server_errors = 0;
	double p50_ms = 0;
	double p90_ms = 0;
	double p99_ms = 0;
	double max_ms = 0;
	idx_t requests_total = 0;
	idx_t client_errors_total = 0;
	idx_t server_errors_total = 0;
	double duration_total_ms = 0;
	std::array<double, QUACKAPI_STAGES> stage_total_ms {};
	//! Requests since the server started, by duration. Bucket i ends at 2^(i+1) microseconds; the last has no end.
	std::array<idx_t, QUACKAPI_LATENCY_OCTAVES> latency_total {};
};

//! What one server is doing now and did over the last minute.
class QuackapiLive {
public:
	QuackapiLive();

	//! A slot this registry lists for as long as the caller keeps it.
	std::shared_ptr<QuackapiLiveSlot> AddSlot();
	std::vector<QuackapiActiveRequest> ActiveRequests() const;
	//! Whether a request of this route has been waiting for its SQL for longer than `limit`.
	bool QueryRunsLonger(const string &route_name, std::chrono::seconds limit) const;
	//! Interrupts the query of every request with this ID. False when none is running one.
	bool Cancel(const string &request_id);
	//! Interrupts the query of every request.
	void CancelAll();

	void CountRequest(const string &route_name, const string &route_path, int status, double duration_ms,
	                  const QuackapiStageTimes &stages);
	std::vector<QuackapiRouteStats> RouteStats() const;
	//! What was counted for a dropped route goes a minute later, with the next change. Until then, whoever reads the
	//! counters still sees its last requests.
	void RoutesChanged(const vector<string> &dropped, const vector<QuackapiRoute> &added);

private:
	static constexpr idx_t SLICE_SEC = 5;
	//! Twelve complete slices, and the one being filled.
	static constexpr idx_t SLICES = 13;
	//! Eight latency buckets per doubling from 1 microsecond, so a percentile is within about 5%.
	static constexpr idx_t BUCKETS = 8 * QUACKAPI_LATENCY_OCTAVES;

	struct Slice {
		int64_t index = -1;
		uint32_t requests = 0, client_errors = 0, server_errors = 0;
		double max_ms = 0;
		std::array<uint32_t, BUCKETS> buckets {};
	};
	struct Route {
		string path;
		//! The slice in which it was dropped, or -1.
		int64_t dropped = -1;
		idx_t requests = 0, client_errors = 0, server_errors = 0;
		double duration_ms = 0;
		std::array<double, QUACKAPI_STAGES> stage_ms {};
		std::array<idx_t, QUACKAPI_LATENCY_OCTAVES> latency {};
		std::array<Slice, SLICES> slices;
	};

	//! With no ID, every request.
	bool CancelRequests(const string *request_id);
	static idx_t BucketOf(double duration_ms);
	static double BucketMillis(idx_t bucket);
	int64_t SliceNow() const;

	const std::chrono::steady_clock::time_point created;
	mutable std::mutex slots_mutex;
	std::vector<std::weak_ptr<QuackapiLiveSlot>> slots;
	mutable std::mutex routes_mutex;
	unordered_map<string, unique_ptr<Route>> routes;
};

//! Marks this worker busy from a request's first byte to its response's last.
class QuackapiServingScope {
public:
	explicit QuackapiServingScope(QuackapiLive &live);
	~QuackapiServingScope();
	QuackapiServingScope(const QuackapiServingScope &) = delete;
	QuackapiServingScope &operator=(const QuackapiServingScope &) = delete;

	//! True once somebody cancelled the request this worker is serving. For streams, which check between polls.
	static bool Cancelled();
	//! The same, and until `deadline` ends a cancellation also interrupts the query of this stream that starts now.
	static void Querying(const QuackapiQueryDeadline &deadline);
	//! Names the request before its handling begins, for a query that runs while a WebSocket upgrade is decided.
	static void Identify(const QuackapiActiveRequest &named);
};

//! Describes the request being handled to the live view, on every way out of the handler.
class QuackapiHandlingScope {
public:
	explicit QuackapiHandlingScope(QuackapiLive &live);
	~QuackapiHandlingScope();
	QuackapiHandlingScope(const QuackapiHandlingScope &) = delete;
	QuackapiHandlingScope &operator=(const QuackapiHandlingScope &) = delete;

	void Identify(const string &request_id, const string &method, const string &path, const string &client_ip);
	void Matched(const string &route_name, const string &route_path);
	//! The handler's SQL starts; until `deadline` ends, Cancel() can interrupt it.
	void Querying(const QuackapiQueryDeadline &deadline);
	void Streaming();
	//! From here on the caller asks Cancelled() while it waits, so there is something to cancel without a query.
	void Polling();
	bool Cancelled() const;

private:
	std::shared_ptr<QuackapiLiveSlot> slot;
	//! False for quackapi_request(), which has no worker.
	bool on_worker;
};

const char *QuackapiRequestStageName(QuackapiRequestStage stage);

} // namespace duckdb
