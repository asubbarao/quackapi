#pragma once

#include "duckdb/common/common.hpp"

#include <array>
#include <chrono>

namespace duckdb {

//! The parts of a request, in the order they run. Each runs at most once, so their times add up to the
//! request's and their order places them on its timeline.
enum class QuackapiStage : uint8_t {
	ROUTE,   // built-in routes and matching the path
	AUTH,    // sign-in, rate limit and row policies
	SETUP,   // the request's connection, and middleware before the handler
	PARAMS,  // reading path, query, header, cookie and body values
	PREPARE, // the handler's remembered parameters, or DuckDB's Prepare
	BIND,    // checking and converting each value
	EXECUTE, // the handler's SQL
	ENCODE,  // writing the rows as the response body, which fetches them when the handler streams
	FINISH   // middleware after the handler, headers and compression
};

static constexpr idx_t QUACKAPI_STAGES = 9;

//! Milliseconds per stage. Negative: the request was answered before that stage.
struct QuackapiStageTimes {
	QuackapiStageTimes() {
		ms.fill(-1);
	}
	double operator[](QuackapiStage stage) const {
		return ms[static_cast<idx_t>(stage)];
	}
	std::array<double, QUACKAPI_STAGES> ms;
};

//! "route", "auth" and so on.
const char *QuackapiStageName(QuackapiStage stage);

//! Splits a request's time into stages with one clock read per stage.
class QuackapiStageClock {
public:
	using time_point = std::chrono::steady_clock::time_point;

	explicit QuackapiStageClock(time_point start) : started(start) {
	}
	//! Ends the current stage and begins `next`.
	void Enter(QuackapiStage next) {
		const auto now = std::chrono::steady_clock::now();
		End(now);
		stage = next;
		started = now;
	}
	//! Leaves the time since `from` out of the current stage.
	void Skip(time_point from) {
		started += std::chrono::steady_clock::now() - from;
	}
	//! Ends the last stage.
	const QuackapiStageTimes &Stop(time_point now) {
		End(now);
		started = now;
		return times;
	}

private:
	void End(time_point now) {
		auto &ms = times.ms[static_cast<idx_t>(stage)];
		ms = (ms < 0 ? 0 : ms) + std::chrono::duration<double, std::milli>(now - started).count();
	}

	time_point started;
	QuackapiStage stage = QuackapiStage::ROUTE;
	QuackapiStageTimes times;
};

//! How a handler is run, fastest first.
enum class QuackapiExecutionPath : uint8_t {
	NONE,         // no handler ran
	DIRECT,       // reads no table: evaluated without a query
	INDEX_LOOKUP, // one indexed lookup: DuckDB's index scan without its optimizer
	POSTGRES,     // one postgres_query call, sent without planning a DuckDB query
	PLANNED,      // DuckDB plans it once per request
	REPLANNED,    // DuckDB plans it twice per request: to learn its parameters, and to run it
	REQUEST_SQL   // AS $sql: runs the SQL in the request
};

//! "direct", "index_lookup" and so on; null for NONE.
const char *QuackapiExecutionPathName(QuackapiExecutionPath path);

} // namespace duckdb
