#include "quackapi_live.hpp"

#include "duckdb/common/helper.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_state.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {

using LiveClock = std::chrono::steady_clock;

static double MillisSince(LiveClock::time_point start, LiveClock::time_point now) {
	return std::chrono::duration<double, std::milli>(now - start).count();
}

//! The calling worker's slot. A worker thread belongs to one server and ends with it.
static thread_local std::shared_ptr<QuackapiLiveSlot> worker_slot;
//! Set while the worker's request has not reached a handler. A handler that finds it unset
//! (quackapi_request(), also from inside another handler) describes itself in a slot of its own.
static thread_local bool worker_slot_unclaimed = false;

static void EnterStage(QuackapiLiveSlot &slot, QuackapiRequestStage stage) {
	slot.request.stage = stage;
	slot.stage_started = LiveClock::now();
}

static void Begin(QuackapiLiveSlot &slot, bool on_worker) {
	std::lock_guard<std::mutex> guard(slot.mutex);
	// clear() keeps the capacity, so a busy worker stops allocating.
	slot.request.request_id.clear();
	slot.request.method.clear();
	slot.request.path.clear();
	slot.request.route_name.clear();
	slot.request.route_path.clear();
	slot.request.client_ip.clear();
	slot.request.cancelled = false;
	slot.polls = false;
	slot.request.on_worker = on_worker;
	EnterStage(slot, QuackapiRequestStage::READING);
	slot.started = slot.stage_started;
	slot.active = true;
}

const char *QuackapiRequestStageName(QuackapiRequestStage stage) {
	switch (stage) {
	case QuackapiRequestStage::READING:
		return "reading";
	case QuackapiRequestStage::HANDLING:
		return "handling";
	case QuackapiRequestStage::QUERY:
		return "query";
	case QuackapiRequestStage::WRITING:
		return "writing";
	default:
		return "streaming";
	}
}

QuackapiLive::QuackapiLive() : created(LiveClock::now()) {
}

std::shared_ptr<QuackapiLiveSlot> QuackapiLive::AddSlot() {
	auto slot = std::make_shared<QuackapiLiveSlot>();
	std::lock_guard<std::mutex> guard(slots_mutex);
	slots.erase(std::remove_if(slots.begin(), slots.end(),
	                           [](const std::weak_ptr<QuackapiLiveSlot> &item) { return item.expired(); }),
	            slots.end());
	slots.push_back(slot);
	return slot;
}

//! Calls `visit` for each slot that serves a request, with the slot locked.
template <class VISIT>
static void ForEachActive(const std::vector<std::weak_ptr<QuackapiLiveSlot>> &slots, VISIT visit) {
	for (auto &item : slots) {
		auto slot = item.lock();
		if (!slot) {
			continue;
		}
		std::lock_guard<std::mutex> guard(slot->mutex);
		if (slot->active) {
			visit(*slot);
		}
	}
}

std::vector<QuackapiActiveRequest> QuackapiLive::ActiveRequests() const {
	std::vector<QuackapiActiveRequest> result;
	std::lock_guard<std::mutex> guard(slots_mutex);
	ForEachActive(slots, [&](QuackapiLiveSlot &slot) {
		const auto now = LiveClock::now();
		result.push_back(slot.request);
		result.back().age_ms = MillisSince(slot.started, now);
		result.back().stage_ms = MillisSince(slot.stage_started, now);
	});
	return result;
}

bool QuackapiLive::QueryRunsLonger(const string &route_name, std::chrono::seconds limit) const {
	for (auto &request : ActiveRequests()) {
		if (request.on_worker && request.route_name == route_name && request.stage == QuackapiRequestStage::QUERY &&
		    request.stage_ms > 1000.0 * static_cast<double>(limit.count())) {
			return true;
		}
	}
	return false;
}

bool QuackapiLive::Cancel(const string &request_id) {
	return !request_id.empty() && CancelRequests(&request_id);
}

void QuackapiLive::CancelAll() {
	CancelRequests(nullptr);
}

bool QuackapiLive::CancelRequests(const string *request_id) {
	bool found = false;
	std::lock_guard<std::mutex> guard(slots_mutex);
	ForEachActive(slots, [&](QuackapiLiveSlot &slot) {
		if (request_id && slot.request.request_id != *request_id) {
			return;
		}
		auto query = slot.query.lock();
		const bool interrupted = query && QuackapiCancelQuery(*query);
		if (interrupted || slot.polls || slot.request.stage == QuackapiRequestStage::STREAMING) {
			slot.request.cancelled = true;
			found = true;
		}
	});
	return found;
}

idx_t QuackapiLive::BucketOf(double duration_ms) {
	const auto micros = duration_ms * 1000;
	if (!(micros > 1)) {
		return 0;
	}
	return MinValue<idx_t>(BUCKETS - 1, static_cast<idx_t>(std::log2(micros) * 8));
}

double QuackapiLive::BucketMillis(idx_t bucket) {
	return std::exp2((static_cast<double>(bucket) + 0.5) / 8) / 1000;
}

int64_t QuackapiLive::SliceNow() const {
	return std::chrono::duration_cast<std::chrono::seconds>(LiveClock::now() - created).count() /
	       static_cast<int64_t>(SLICE_SEC);
}

void QuackapiLive::RoutesChanged(const vector<string> &dropped, const vector<QuackapiRoute> &added) {
	const auto index = SliceNow();
	std::lock_guard<std::mutex> guard(routes_mutex);
	auto mark = [&](const string &name, int64_t when) {
		auto found = routes.find(name);
		if (found != routes.end()) {
			found->second->dropped = when;
		}
	};
	for (auto &name : dropped) {
		mark(name, index);
	}
	for (auto &route : added) {
		mark(route.name, -1);
	}
	for (auto it = routes.begin(); it != routes.end();) {
		const bool gone = it->second->dropped >= 0 && index - it->second->dropped >= static_cast<int64_t>(SLICES);
		it = gone ? routes.erase(it) : std::next(it);
	}
}

void QuackapiLive::CountRequest(const string &route_name, const string &route_path, int status, double duration_ms,
                                const QuackapiStageTimes &stages) {
	const auto bucket = BucketOf(duration_ms);
	const auto index = SliceNow();
	const bool client_error = status >= 400 && status < 500;
	const bool server_error = status >= 500;
	std::lock_guard<std::mutex> guard(routes_mutex);
	auto &route = routes[route_name];
	if (!route) {
		route = make_uniq<Route>();
	}
	if (route->path != route_path) {
		route->path = route_path;
	}
	route->requests++;
	route->client_errors += client_error;
	route->server_errors += server_error;
	route->duration_ms += duration_ms;
	route->latency[bucket / 8]++;
	for (idx_t i = 0; i < QUACKAPI_STAGES; i++) {
		route->stage_ms[i] += MaxValue<double>(0, stages.ms[i]);
	}
	auto &slice = route->slices[static_cast<idx_t>(index) % SLICES];
	if (slice.index != index) {
		slice = Slice();
		slice.index = index;
	}
	slice.requests++;
	slice.client_errors += client_error;
	slice.server_errors += server_error;
	slice.max_ms = MaxValue(slice.max_ms, duration_ms);
	slice.buckets[bucket]++;
}

std::vector<QuackapiRouteStats> QuackapiLive::RouteStats() const {
	std::vector<QuackapiRouteStats> result;
	const auto index = SliceNow();
	const auto oldest = MaxValue<int64_t>(0, index - static_cast<int64_t>(SLICES) + 1);
	const auto window_start = created + std::chrono::seconds(oldest * static_cast<int64_t>(SLICE_SEC));
	const auto window_sec = MillisSince(window_start, LiveClock::now()) / 1000;
	std::lock_guard<std::mutex> guard(routes_mutex);
	for (auto &entry : routes) {
		auto &route = *entry.second;
		QuackapiRouteStats stats;
		stats.route_name = entry.first;
		stats.route_path = route.path;
		stats.window_sec = window_sec;
		stats.requests_total = route.requests;
		stats.client_errors_total = route.client_errors;
		stats.server_errors_total = route.server_errors;
		stats.duration_total_ms = route.duration_ms;
		stats.stage_total_ms = route.stage_ms;
		stats.latency_total = route.latency;
		std::array<idx_t, BUCKETS> buckets {};
		for (auto &slice : route.slices) {
			if (slice.index < oldest) {
				continue;
			}
			stats.requests += slice.requests;
			stats.client_errors += slice.client_errors;
			stats.server_errors += slice.server_errors;
			stats.max_ms = MaxValue(stats.max_ms, slice.max_ms);
			for (idx_t i = 0; i < BUCKETS; i++) {
				buckets[i] += slice.buckets[i];
			}
		}
		auto percentile = [&](double fraction) {
			const auto rank = static_cast<idx_t>(std::ceil(fraction * static_cast<double>(stats.requests)));
			idx_t seen = 0;
			for (idx_t i = 0; i < BUCKETS; i++) {
				seen += buckets[i];
				if (seen >= rank) {
					return MinValue(BucketMillis(i), stats.max_ms);
				}
			}
			return stats.max_ms;
		};
		if (stats.requests > 0) {
			stats.p50_ms = percentile(0.5);
			stats.p90_ms = percentile(0.9);
			stats.p99_ms = percentile(0.99);
		}
		result.push_back(std::move(stats));
	}
	return result;
}

QuackapiServingScope::QuackapiServingScope(QuackapiLive &live) {
	if (!worker_slot) {
		worker_slot = live.AddSlot();
	}
	Begin(*worker_slot, true);
	worker_slot_unclaimed = true;
}

QuackapiServingScope::~QuackapiServingScope() {
	worker_slot_unclaimed = false;
	std::lock_guard<std::mutex> guard(worker_slot->mutex);
	worker_slot->active = false;
	worker_slot->query.reset();
}

bool QuackapiServingScope::Cancelled() {
	if (!worker_slot) {
		return false;
	}
	std::lock_guard<std::mutex> guard(worker_slot->mutex);
	return worker_slot->active && worker_slot->request.cancelled;
}

void QuackapiServingScope::Identify(const QuackapiActiveRequest &named) {
	if (!worker_slot) {
		return;
	}
	std::lock_guard<std::mutex> guard(worker_slot->mutex);
	auto &request = worker_slot->request;
	request.request_id = named.request_id;
	request.method = named.method;
	request.path = named.path;
	request.client_ip = named.client_ip;
	request.route_name = named.route_name;
	request.route_path = named.route_path;
}

void QuackapiServingScope::Querying(const QuackapiQueryDeadline &deadline) {
	auto query = deadline.State().lock();
	if (!worker_slot || !query) {
		return;
	}
	std::lock_guard<std::mutex> guard(worker_slot->mutex);
	worker_slot->query = query;
	if (worker_slot->active && worker_slot->request.cancelled) {
		// Cancelled between two queries, when there was none to interrupt.
		QuackapiCancelQuery(*query);
	}
}

QuackapiHandlingScope::QuackapiHandlingScope(QuackapiLive &live) : on_worker(worker_slot_unclaimed) {
	if (on_worker) {
		slot = worker_slot;
		worker_slot_unclaimed = false;
		return;
	}
	slot = live.AddSlot();
	Begin(*slot, false);
}

QuackapiHandlingScope::~QuackapiHandlingScope() {
	std::lock_guard<std::mutex> guard(slot->mutex);
	slot->query.reset();
	if (!on_worker) {
		slot->active = false;
	} else if (slot->request.stage != QuackapiRequestStage::STREAMING) {
		EnterStage(*slot, QuackapiRequestStage::WRITING);
	}
}

void QuackapiHandlingScope::Identify(const string &request_id, const string &method, const string &path,
                                     const string &client_ip) {
	std::lock_guard<std::mutex> guard(slot->mutex);
	slot->request.request_id = request_id;
	slot->request.method = method;
	slot->request.path = path;
	slot->request.client_ip = client_ip;
	EnterStage(*slot, QuackapiRequestStage::HANDLING);
}

void QuackapiHandlingScope::Matched(const string &route_name, const string &route_path) {
	std::lock_guard<std::mutex> guard(slot->mutex);
	slot->request.route_name = route_name;
	slot->request.route_path = route_path;
}

void QuackapiHandlingScope::Querying(const QuackapiQueryDeadline &deadline) {
	std::lock_guard<std::mutex> guard(slot->mutex);
	slot->query = deadline.State();
	EnterStage(*slot, QuackapiRequestStage::QUERY);
}

void QuackapiHandlingScope::Streaming() {
	std::lock_guard<std::mutex> guard(slot->mutex);
	EnterStage(*slot, QuackapiRequestStage::STREAMING);
}

void QuackapiHandlingScope::Polling() {
	std::lock_guard<std::mutex> guard(slot->mutex);
	slot->polls = true;
}

bool QuackapiHandlingScope::Cancelled() const {
	std::lock_guard<std::mutex> guard(slot->mutex);
	return slot->request.cancelled;
}

} // namespace duckdb
