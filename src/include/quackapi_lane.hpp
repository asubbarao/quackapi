//===----------------------------------------------------------------------===//
// quackapi_lane.hpp
//
// CREATE LANE: a limit with a name. Whatever names the lane (quackapi_selfdispatch, quackapi_fetch, quackapi_run,
// a queue) shares it: every query, route and schedule of the process together starts no more than the lane allows.
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

#include "quackapi_registry.hpp"

namespace duckdb {

class ClientContext;
class Connection;
class DatabaseInstance;

using quackapi_time_t = std::chrono::steady_clock::time_point;

//! What CREATE LANE says.
struct QuackapiLane {
	static constexpr QuackapiKind KIND {"lane", "Lane", "LANE"};

	string name;
	//! At most this many starts in any `window_ms`. 0: as many as you like.
	int64_t starts = 0;
	int64_t window_ms = 0;
	//! At most this many running. 0: as many as you like.
	int32_t at_once = 0;
	//! How often a call that the other server refused (429, or 503 with Retry-After) is sent again.
	int32_t retry_refused = 3;

	//! '10/1s', or an empty string.
	string RateText() const;
};

//! What a lane is doing.
struct QuackapiLaneStatus {
	QuackapiLane lane;
	int64_t running = 0;
	int64_t waiting = 0;
	//! Starts it would allow right now. Negative: no limit.
	int64_t free_now = 0;
	//! Until it allows the next one, 0 when it does now. Negative: when something that runs has ended.
	int64_t next_start_ms = 0;
	int64_t started = 0;
	int64_t refused = 0;
};

//! The live side of one lane. It outlives CREATE OR REPLACE, which changes its limits and forgets nothing, and DROP,
//! for as long as somebody holds a turn.
class QuackapiLaneGate {
public:
	explicit QuackapiLaneGate(QuackapiLane lane);

	QuackapiLane Limits() const;
	void Change(const QuackapiLane &lane);
	QuackapiLaneStatus Status() const;

	//! Takes a turn when the lane allows a start now. Otherwise `look_again` is when that may have changed.
	bool TryStart(quackapi_time_t &look_again);
	//! One more start by somebody who has a turn, for a call that is sent again. It does not count as running twice.
	bool TryStartAgain(quackapi_time_t &look_again);
	void End();
	//! For a turn that was taken and not used: it does not count as a start either.
	void NotUsed();
	//! The other server said when to come back: nothing starts before `until`.
	void Refused(quackapi_time_t until);
	//! Until something ended or `until` has come, at most 20 ms, so that the caller can look at its own deadline.
	void WaitForChange(quackapi_time_t until);
	void CountWaiting(int64_t change);

private:
	//! When the rate allows the next start. Expects the lock.
	quackapi_time_t NextStart(quackapi_time_t now);
	//! Counts a start when the rate allows one now. Expects the lock.
	bool CountStart(quackapi_time_t now, quackapi_time_t &look_again);

	mutable std::mutex mutex;
	std::condition_variable changed;
	QuackapiLane lane;
	//! When the starts of the last window were, the oldest first.
	std::deque<quackapi_time_t> recent;
	quackapi_time_t paused_until;
	int64_t running = 0;
	int64_t waiting = 0;
	int64_t started = 0;
	int64_t refused = 0;
};

//! The right to run in a lane. Gives it back when destroyed.
class QuackapiLaneTurn {
public:
	QuackapiLaneTurn() = default;
	//! For a turn that TryStart() gave.
	explicit QuackapiLaneTurn(std::shared_ptr<QuackapiLaneGate> gate_p) : gate(std::move(gate_p)) {
	}
	QuackapiLaneTurn(QuackapiLaneTurn &&other) noexcept : gate(std::move(other.gate)) {
		other.gate.reset();
	}
	QuackapiLaneTurn &operator=(QuackapiLaneTurn &&other) noexcept {
		if (this != &other) {
			End();
			gate = std::move(other.gate);
			other.gate.reset();
		}
		return *this;
	}
	~QuackapiLaneTurn() {
		End();
	}
	void End() {
		if (gate) {
			gate->End();
			gate.reset();
		}
	}
	void NotUsed() {
		if (gate) {
			gate->NotUsed();
			gate.reset();
		}
	}
	const std::shared_ptr<QuackapiLaneGate> &Gate() const {
		return gate;
	}

private:
	std::shared_ptr<QuackapiLaneGate> gate;
};

//! The lanes of one database.
class QuackapiLanes {
public:
	using Definition = QuackapiLane;

	void Add(const QuackapiLane &lane, bool or_replace);
	bool Drop(const string &name);
	vector<QuackapiLane> Snapshot();
	vector<QuackapiLaneStatus> Status();
	//! Throws when there is none of that name.
	std::shared_ptr<QuackapiLaneGate> Get(const string &name);
	//! Nothing when there is none.
	std::shared_ptr<QuackapiLaneGate> Find(const string &name);
	//! Calls `edit(vector<QuackapiLane> &)`, which returns whether it changed the list, and makes the lanes so.
	template <class EDIT>
	void Edit(EDIT edit) {
		auto lanes = Snapshot();
		if (edit(lanes)) {
			Set(lanes);
		}
	}
	//! Makes the lanes so. One that is there already keeps its turns, and those who wait for one.
	void Set(const vector<QuackapiLane> &lanes);
	//! Takes over the lanes of `from` with their turns, so that both count the same ones.
	void Share(QuackapiLanes &from);

private:
	std::mutex mutex;
	case_insensitive_tree_t<std::shared_ptr<QuackapiLaneGate>> gates;
};

//! Waits for a turn. False when `deadline` came first or `stopped` answered true; no turn is held then.
bool QuackapiWaitForTurn(const std::shared_ptr<QuackapiLaneGate> &gate, quackapi_time_t deadline,
                         const std::function<bool()> &stopped, QuackapiLaneTurn &turn);

//! The rows of one call, each in its lane or in none, in the order in which they were given. A lane that is full does
//! not hold up the others. One thread uses it.
class QuackapiLaneLine {
public:
	~QuackapiLaneLine();
	//! `gate` is empty for a row that may start at once.
	void Add(idx_t row, const std::shared_ptr<QuackapiLaneGate> &gate);
	bool Empty() const;
	//! The first row whose lane allows a start. False when there is none: then `look_again` is when to ask again.
	bool Next(idx_t &row, QuackapiLaneTurn &turn, quackapi_time_t &look_again);
	//! Takes out all that are left.
	vector<std::pair<idx_t, std::shared_ptr<QuackapiLaneGate>>> TakeRest();

private:
	struct Lane {
		std::shared_ptr<QuackapiLaneGate> gate;
		std::deque<idx_t> rows;
	};
	vector<Lane> lanes;
};

//! The lanes in which the SQL of a connection already runs. What it calls in the same lane needs no second turn, which
//! could never come in a lane that runs one at a time.
void QuackapiSetLanes(Connection &connection, vector<std::shared_ptr<QuackapiLaneGate>> lanes);
//! The outermost first.
vector<std::shared_ptr<QuackapiLaneGate>> QuackapiGetLanes(ClientContext &context);

//! What `lane := name` means for one call.
struct QuackapiLaneUse {
	//! Where it takes a turn first. Empty when it names no lane, or one that the caller is in already.
	std::shared_ptr<QuackapiLaneGate> turn;
	//! The innermost lane that it runs in, which can be one of the caller's.
	std::shared_ptr<QuackapiLaneGate> lane;
};
//! `name` may be NULL. Throws when there is no such lane.
QuackapiLaneUse QuackapiUseLane(ClientContext &context, const Value &name);

ParserExtension LaneDdlParserExtension();
//! quackapi_lanes()
void RegisterQuackapiLaneFunctions(ExtensionLoader &loader);

} // namespace duckdb
