#include "quackapi_lane.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"

#include <algorithm>

namespace duckdb {

namespace {

constexpr auto LONGEST_WAIT = std::chrono::milliseconds(20);
constexpr const char *LANE_STATE = "quackapi.lanes";

string DurationText(int64_t milliseconds) {
	for (auto &unit : {std::make_pair(3600000LL, "h"), std::make_pair(60000LL, "m"), std::make_pair(1000LL, "s")}) {
		if (milliseconds % unit.first == 0) {
			return std::to_string(milliseconds / unit.first) + unit.second;
		}
	}
	return std::to_string(milliseconds) + "ms";
}

} // namespace

string QuackapiLane::RateText() const {
	return starts == 0 ? string() : std::to_string(starts) + "/" + DurationText(window_ms);
}

//===--------------------------------------------------------------------===//
// QuackapiLaneGate
//===--------------------------------------------------------------------===//

QuackapiLaneGate::QuackapiLaneGate(QuackapiLane lane_p) : lane(std::move(lane_p)) {
}

QuackapiLane QuackapiLaneGate::Limits() const {
	std::lock_guard<std::mutex> guard(mutex);
	return lane;
}

void QuackapiLaneGate::Change(const QuackapiLane &new_lane) {
	{
		std::lock_guard<std::mutex> guard(mutex);
		auto name = lane.name;
		lane = new_lane;
		lane.name = std::move(name);
	}
	changed.notify_all();
}

void QuackapiLaneGate::Forget(quackapi_time_t now) {
	const auto window = std::chrono::milliseconds(lane.window_ms);
	while (!recent.empty() && (lane.starts == 0 || recent.front() + window <= now)) {
		recent.pop_front();
	}
}

quackapi_time_t QuackapiLaneGate::NextStart(quackapi_time_t now) {
	Forget(now);
	auto next = std::max(now, paused_until);
	if (lane.starts > 0 && recent.size() >= static_cast<size_t>(lane.starts)) {
		// After a change to a lower rate, more starts than it allows can be recent.
		const auto last = recent[recent.size() - static_cast<size_t>(lane.starts)];
		next = std::max(next, last + std::chrono::milliseconds(lane.window_ms));
	}
	return next;
}

QuackapiLaneStatus QuackapiLaneGate::Status() const {
	std::lock_guard<std::mutex> guard(mutex);
	auto &self = const_cast<QuackapiLaneGate &>(*this);
	const auto now = std::chrono::steady_clock::now();
	const auto next = self.NextStart(now);
	QuackapiLaneStatus status;
	status.lane = lane;
	status.running = running;
	status.waiting = waiting;
	status.started = started;
	status.refused = refused;
	const bool full = lane.at_once > 0 && running >= lane.at_once;
	status.next_start_ms =
	    full ? -1
	         : std::chrono::duration_cast<std::chrono::milliseconds>(next - now + std::chrono::microseconds(999))
	               .count();
	if (full || next > now) {
		status.free_now = 0;
	} else {
		status.free_now = -1;
		if (lane.starts > 0) {
			status.free_now = lane.starts - NumericCast<int64_t>(recent.size());
		}
		if (lane.at_once > 0) {
			const auto room = lane.at_once - running;
			status.free_now = status.free_now < 0 ? room : std::min(status.free_now, room);
		}
	}
	return status;
}

bool QuackapiLaneGate::TryStart(quackapi_time_t &look_again) {
	std::lock_guard<std::mutex> guard(mutex);
	const auto now = std::chrono::steady_clock::now();
	if (lane.at_once > 0 && running >= lane.at_once) {
		look_again = now + LONGEST_WAIT;
		return false;
	}
	look_again = NextStart(now);
	if (look_again > now) {
		return false;
	}
	if (lane.starts > 0) {
		recent.push_back(now);
	}
	running++;
	started++;
	return true;
}

bool QuackapiLaneGate::TryStartAgain(quackapi_time_t &look_again) {
	std::lock_guard<std::mutex> guard(mutex);
	const auto now = std::chrono::steady_clock::now();
	look_again = NextStart(now);
	if (look_again > now) {
		return false;
	}
	if (lane.starts > 0) {
		recent.push_back(now);
	}
	started++;
	return true;
}

void QuackapiLaneGate::End() {
	{
		std::lock_guard<std::mutex> guard(mutex);
		running--;
	}
	changed.notify_all();
}

void QuackapiLaneGate::NotUsed() {
	{
		std::lock_guard<std::mutex> guard(mutex);
		running--;
		started--;
		if (!recent.empty()) {
			recent.pop_back();
		}
	}
	changed.notify_all();
}

void QuackapiLaneGate::Refused(quackapi_time_t until) {
	std::lock_guard<std::mutex> guard(mutex);
	refused++;
	paused_until = std::max(paused_until, until);
}

void QuackapiLaneGate::WaitForChange(quackapi_time_t until) {
	std::unique_lock<std::mutex> guard(mutex);
	changed.wait_until(guard, std::min(until, std::chrono::steady_clock::now() + LONGEST_WAIT));
}

void QuackapiLaneGate::CountWaiting(int64_t change) {
	std::lock_guard<std::mutex> guard(mutex);
	waiting += change;
}

bool QuackapiWaitForTurn(const std::shared_ptr<QuackapiLaneGate> &gate, quackapi_time_t deadline,
                         const std::function<bool()> &stopped, QuackapiLaneTurn &turn) {
	struct Waiting {
		QuackapiLaneGate &gate;
		explicit Waiting(QuackapiLaneGate &gate_p) : gate(gate_p) {
			gate.CountWaiting(1);
		}
		~Waiting() {
			gate.CountWaiting(-1);
		}
	} waiting(*gate);
	while (true) {
		if (stopped && stopped()) {
			return false;
		}
		quackapi_time_t look_again;
		if (std::chrono::steady_clock::now() >= deadline) {
			return false;
		}
		if (gate->TryStart(look_again)) {
			turn = QuackapiLaneTurn(gate);
			return true;
		}
		gate->WaitForChange(std::min(look_again, deadline));
	}
}

//===--------------------------------------------------------------------===//
// QuackapiLanes
//===--------------------------------------------------------------------===//

void QuackapiLanes::Add(const QuackapiLane &lane, bool or_replace) {
	std::lock_guard<std::mutex> guard(mutex);
	auto existing = gates.find(lane.name);
	or_replace = QuackapiMayReplace(typeid(QuackapiLane), lane.name, existing != gates.end(), or_replace);
	if (existing == gates.end()) {
		gates.emplace(lane.name, std::make_shared<QuackapiLaneGate>(lane));
		return;
	}
	if (!or_replace) {
		throw InvalidInputException("Lane \"%s\" already exists — use CREATE OR REPLACE LANE", lane.name);
	}
	existing->second->Change(lane);
}

bool QuackapiLanes::Drop(const string &name) {
	std::lock_guard<std::mutex> guard(mutex);
	return gates.erase(name) > 0;
}

void QuackapiLanes::Set(const vector<QuackapiLane> &lanes) {
	std::lock_guard<std::mutex> guard(mutex);
	auto before = std::move(gates);
	gates.clear();
	for (auto &lane : lanes) {
		auto existing = before.find(lane.name);
		if (existing == before.end()) {
			gates.emplace(lane.name, std::make_shared<QuackapiLaneGate>(lane));
		} else {
			existing->second->Change(lane);
			gates.insert(*existing);
		}
	}
}

void QuackapiLanes::Share(QuackapiLanes &from) {
	std::scoped_lock guards(mutex, from.mutex);
	gates = from.gates;
}

vector<QuackapiLane> QuackapiLanes::Snapshot() {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiLane> lanes;
	for (auto &gate : gates) {
		lanes.push_back(gate.second->Limits());
	}
	return lanes;
}

vector<QuackapiLaneStatus> QuackapiLanes::Status() {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiLaneStatus> status;
	for (auto &gate : gates) {
		status.push_back(gate.second->Status());
	}
	return status;
}

std::shared_ptr<QuackapiLaneGate> QuackapiLanes::Get(const string &name) {
	auto gate = Find(name);
	if (!gate) {
		throw InvalidInputException("Lane \"%s\" does not exist — CREATE LANE first", name);
	}
	return gate;
}

std::shared_ptr<QuackapiLaneGate> QuackapiLanes::Find(const string &name) {
	std::lock_guard<std::mutex> guard(mutex);
	auto gate = gates.find(name);
	return gate == gates.end() ? nullptr : gate->second;
}

//===--------------------------------------------------------------------===//
// QuackapiLaneLine
//===--------------------------------------------------------------------===//

QuackapiLaneLine::~QuackapiLaneLine() {
	TakeRest();
}

void QuackapiLaneLine::Add(idx_t row, const std::shared_ptr<QuackapiLaneGate> &gate) {
	auto lane = std::find_if(lanes.begin(), lanes.end(), [&](const Lane &entry) { return entry.gate == gate; });
	if (lane == lanes.end()) {
		lanes.push_back({gate, {}});
		lane = lanes.end() - 1;
	}
	lane->rows.push_back(row);
	if (gate) {
		gate->CountWaiting(1);
	}
}

bool QuackapiLaneLine::Empty() const {
	return std::all_of(lanes.begin(), lanes.end(), [](const Lane &lane) { return lane.rows.empty(); });
}

bool QuackapiLaneLine::Next(idx_t &row, QuackapiLaneTurn &turn, quackapi_time_t &look_again) {
	look_again = quackapi_time_t::max();
	vector<Lane *> order;
	for (auto &lane : lanes) {
		if (!lane.rows.empty()) {
			order.push_back(&lane);
		}
	}
	// The row that was given first goes first, so A, B, A, B leaves in that order as long as both lanes have room.
	std::sort(order.begin(), order.end(),
	          [](const Lane *left, const Lane *right) { return left->rows.front() < right->rows.front(); });
	for (auto lane : order) {
		if (lane->gate) {
			quackapi_time_t lane_look_again;
			if (!lane->gate->TryStart(lane_look_again)) {
				look_again = std::min(look_again, lane_look_again);
				continue;
			}
			turn = QuackapiLaneTurn(lane->gate);
			lane->gate->CountWaiting(-1);
		}
		row = lane->rows.front();
		lane->rows.pop_front();
		return true;
	}
	return false;
}

vector<std::pair<idx_t, std::shared_ptr<QuackapiLaneGate>>> QuackapiLaneLine::TakeRest() {
	vector<std::pair<idx_t, std::shared_ptr<QuackapiLaneGate>>> rest;
	for (auto &lane : lanes) {
		for (auto row : lane.rows) {
			rest.emplace_back(row, lane.gate);
		}
		if (lane.gate) {
			lane.gate->CountWaiting(-NumericCast<int64_t>(lane.rows.size()));
		}
	}
	lanes.clear();
	return rest;
}

//===--------------------------------------------------------------------===//
// The lanes a connection is in
//===--------------------------------------------------------------------===//

namespace {

struct LaneState : public ClientContextState {
	vector<std::shared_ptr<QuackapiLaneGate>> held;
};

} // namespace

void QuackapiSetLanes(Connection &connection, vector<std::shared_ptr<QuackapiLaneGate>> lanes) {
	if (lanes.empty() && !connection.context->registered_state->Get<LaneState>(LANE_STATE)) {
		return;
	}
	connection.context->registered_state->GetOrCreate<LaneState>(LANE_STATE)->held = std::move(lanes);
}

vector<std::shared_ptr<QuackapiLaneGate>> QuackapiGetLanes(ClientContext &context) {
	auto state = context.registered_state->Get<LaneState>(LANE_STATE);
	return state ? state->held : vector<std::shared_ptr<QuackapiLaneGate>>();
}

QuackapiLaneUse QuackapiUseLane(ClientContext &context, const Value &name) {
	QuackapiLaneUse use;
	const auto held = QuackapiGetLanes(context);
	if (name.IsNull()) {
		use.lane = held.empty() ? nullptr : held.back();
		return use;
	}
	const auto text = name.GetValue<string>();
	auto &state = QuackapiState::Get(*context.db);
	use.lane = state.Lanes().Find(text);
	if (!use.lane) {
		// A request that began before a reload still has the lanes from then.
		auto old = QuackapiRequestDefinitions::Old(state);
		use.lane = (old ? *old : state).Lanes().Get(text);
	}
	// A lane that runs one at a time would never give a second turn to what is inside.
	if (std::find(held.begin(), held.end(), use.lane) == held.end()) {
		use.turn = use.lane;
	}
	return use;
}

//===--------------------------------------------------------------------===//
// CREATE [OR REPLACE] LANE <name> WITH (rate = '10/1s', at_once = 4, retry_refused = 3) / DROP LANE <name>
//===--------------------------------------------------------------------===//

namespace {

//! '10/1s', '10/s', '5000/1h' or '1/100ms'.
string ParseRate(const string &value, QuackapiLane &lane) {
	static const char *const FORM = "rate must be a number of starts and a time, such as '10/1s' or '5000/1h'";
	const auto slash = value.find('/');
	int32_t starts = 0;
	if (slash == string::npos || !QuackapiParseWholeNumber(QuackapiTrim(value.substr(0, slash)), starts)) {
		return FORM;
	}
	if (starts < 1 || starts > 1000000) {
		return "rate must allow between 1 and 1000000 starts";
	}
	auto time = QuackapiTrim(value.substr(slash + 1));
	if (time.empty()) {
		return FORM;
	}
	if (!StringUtil::CharacterIsDigit(time[0])) {
		time = "1" + time;
	}
	static const QuackapiDurationRule RULE {"time", "the time of a rate must be positive", true, 86400LL * 365};
	auto error = QuackapiParseDuration(time, RULE, lane.window_ms);
	if (!error.empty()) {
		return "rate: " + error;
	}
	if (lane.window_ms < 1 || lane.window_ms > 86400LL * 1000 * 31) {
		return "the time of a rate must be between 1ms and 31 days";
	}
	lane.starts = starts;
	return string();
}

string ApplyLaneOption(QuackapiLane &lane, const string &key, const string &value) {
	auto number = [&](int64_t &target, int32_t least, int32_t most) {
		int32_t parsed = 0;
		if (!QuackapiParseWholeNumber(value, parsed) || parsed < least || parsed > most) {
			return StringUtil::Format("%s must be between %d and %d", key, least, most);
		}
		target = parsed;
		return string();
	};
	if (key == "rate") {
		return ParseRate(value, lane);
	}
	if (key == "at_once") {
		return number(lane.at_once, 1, 10000);
	}
	if (key == "retry_refused") {
		return number(lane.retry_refused, 0, 100);
	}
	return "Unknown LANE option \"" + key + "\" — expected rate, at_once, retry_refused";
}

string ParseLane(string &rest, QuackapiLane &lane) {
	if (!QuackapiConsumeKeyword(rest, "WITH")) {
		return "Expected WITH (rate = '10/1s', at_once = 4) after the lane's name";
	}
	auto error = QuackapiConsumeOptions(
	    rest, [&](const string &key, const string &value) { return ApplyLaneOption(lane, key, value); });
	if (!error.empty()) {
		return error;
	}
	if (!rest.empty()) {
		return "Unexpected tokens after WITH options";
	}
	return lane.starts == 0 && lane.at_once == 0 ? "A lane needs a limit: rate, at_once or both" : string();
}

void RefuseTenant(ClientContext &context) {
	if (!QuackapiGetTenant(context).empty()) {
		throw InvalidInputException("Lanes belong to every tenant, so a tenant's SQL cannot change them");
	}
}

string CreateLane(ClientContext &context, QuackapiLane &lane, bool or_replace) {
	RefuseTenant(context);
	QuackapiState::Get(*context.db).Lanes().Add(lane, or_replace);
	return StringUtil::Format("Lane %s: rate=%s at_once=%s", lane.name, lane.starts ? lane.RateText() : string("none"),
	                          lane.at_once ? std::to_string(lane.at_once) : string("no limit"));
}

string DropLane(ClientContext &context, const string &name) {
	RefuseTenant(context);
	auto &state = QuackapiState::Get(*context.db);
	for (auto &queue : state.Snapshot<QuackapiQueue>()) {
		if (StringUtil::CIEquals(queue.lane, name)) {
			throw InvalidInputException("Queue \"%s\" runs in lane \"%s\": drop or replace the queue first", queue.name,
			                            name);
		}
	}
	if (!state.Lanes().Drop(name)) {
		throw InvalidInputException("Lane \"%s\" does not exist", name);
	}
	return "Dropped lane " + name;
}

} // namespace

ParserExtension LaneDdlParserExtension() {
	return QuackapiNamedStatement<QuackapiLane, ParseLane, CreateLane, DropLane>::Extension();
}

void RegisterQuackapiLaneFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<QuackapiLaneStatus>::Function(
	                             "quackapi_lanes", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"rate", LogicalType::VARCHAR},
	                              {"at_once", LogicalType::BIGINT},
	                              {"retry_refused", LogicalType::BIGINT},
	                              {"running", LogicalType::BIGINT},
	                              {"waiting", LogicalType::BIGINT},
	                              {"free_now", LogicalType::BIGINT},
	                              {"next_start_ms", LogicalType::BIGINT},
	                              {"started", LogicalType::BIGINT},
	                              {"refused", LogicalType::BIGINT}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).Lanes().Status();
	                             },
	                             [](const QuackapiLaneStatus &status) -> vector<Value> {
		                             auto unless_negative = [](int64_t value) {
			                             return value < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(value);
		                             };
		                             auto &lane = status.lane;
		                             return {Value(lane.name),
		                                     lane.starts ? Value(lane.RateText()) : Value(LogicalType::VARCHAR),
		                                     unless_negative(lane.at_once ? lane.at_once : -1),
		                                     Value::BIGINT(lane.retry_refused),
		                                     Value::BIGINT(status.running),
		                                     Value::BIGINT(status.waiting),
		                                     unless_negative(status.free_now),
		                                     unless_negative(status.next_start_ms),
		                                     Value::BIGINT(status.started),
		                                     Value::BIGINT(status.refused)};
	                             }));
}

} // namespace duckdb
