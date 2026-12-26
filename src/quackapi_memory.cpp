#include "quackapi_memory.hpp"

#include "duckdb/common/allocator.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace duckdb {

//! When the last large request finished, in steady clock ticks; 0 once its memory went back.
static std::atomic<int64_t> last_large_request {0};
//! The first large request since memory last went back, in steady clock ticks; 0 when there was none.
static std::atomic<int64_t> first_large_request {0};
//! When a release is over and glibc's limits go back up, in steady clock ticks; 0 outside a release.
static std::atomic<int64_t> release_ends {0};
//! Counts releases, so that each worker thread takes part in each of them once.
static std::atomic<uint64_t> releases {0};
//! Whether QuackapiKeepFreedMemory raised glibc's limits, and so a release has to lower them for a moment.
static std::atomic<bool> limits_raised {false};
//! How long after the last large request its memory is kept for the next one.
static constexpr std::chrono::seconds KEEP_FREED_MEMORY {2};
//! How long it is kept when large requests never stop.
static constexpr std::chrono::seconds KEEP_WHILE_BUSY {60};
//! How long worker threads have to take part in a release. They wake at least once a second.
static constexpr std::chrono::seconds RELEASE_LASTS {3};

static int64_t SteadyTicks() {
	return std::chrono::steady_clock::now().time_since_epoch().count();
}

static void SetKeptMemory(bool keep) {
#ifdef __GLIBC__
	// glibc's own defaults are 128 KB for both.
	mallopt(M_TRIM_THRESHOLD, keep ? 128 * 1024 * 1024 : 128 * 1024);
	mallopt(M_TOP_PAD, keep ? 16 * 1024 * 1024 : 128 * 1024);
#else
	(void)keep;
#endif
}

void QuackapiNoteLargeRequest() {
	const auto now = SteadyTicks();
	last_large_request.store(now, std::memory_order_relaxed);
	if (first_large_request.load(std::memory_order_relaxed) == 0) {
		first_large_request.store(now, std::memory_order_relaxed);
	}
}

void QuackapiReturnFreedMemory() {
	// WHY: freed memory stays with the thread that used it, in glibc and in DuckDB's own allocator, and
	// QuackapiKeepFreedMemory lets glibc keep more of it. After 32 clients fetched a 12 MB answer the process held
	// 1.6 GB, of which 20 MB was in use, and it held that for good. Large requests in a row still reuse their
	// memory; two seconds after the last one it goes back to the system. A server that always has some gives it back
	// once a minute: otherwise it held on to what its busiest moment took, 700 MB where 30 MB was in use.
	const auto now = SteadyTicks();
	auto ends = release_ends.load(std::memory_order_relaxed);
	if (ends != 0) {
		if (now >= ends && release_ends.compare_exchange_strong(ends, 0, std::memory_order_relaxed) &&
		    limits_raised.load(std::memory_order_relaxed)) {
			SetKeptMemory(true);
		}
		return;
	}
	auto at = last_large_request.load(std::memory_order_relaxed);
	auto since = first_large_request.load(std::memory_order_relaxed);
	const bool stopped = at != 0 && std::chrono::steady_clock::duration(now - at) >= KEEP_FREED_MEMORY;
	const bool busy_for_long = since != 0 && std::chrono::steady_clock::duration(now - since) >= KEEP_WHILE_BUSY;
	if ((!stopped && !busy_for_long) || !last_large_request.compare_exchange_strong(at, 0, std::memory_order_relaxed)) {
		return;
	}
	first_large_request.store(0, std::memory_order_relaxed);
	if (limits_raised.load(std::memory_order_relaxed)) {
		SetKeptMemory(false);
	}
	release_ends.store(now + std::chrono::steady_clock::duration(RELEASE_LASTS).count(), std::memory_order_relaxed);
	releases.fetch_add(1, std::memory_order_release);
	// Everything DuckDB's allocator holds free, and in glibc the free memory between allocations.
	Allocator::FlushAll();
}

void QuackapiReturnThreadMemory(uint64_t &seen) {
	const auto current = releases.load(std::memory_order_acquire);
	if (seen == current) {
		return;
	}
	seen = current;
	// What DuckDB's allocator keeps at hand for this thread.
	Allocator::ThreadIdle();
#ifdef __GLIBC__
	// WHY: malloc_trim leaves the free end of every arena but the first where it is, and that is where most of
	// the memory sits. glibc only gives that end back when the thread that owns the arena frees a block of
	// 64 KB or more, so each worker frees one.
	void *volatile block = malloc(128 * 1024);
	free(block);
#endif
}

void QuackapiKeepFreedMemory(vector<string> &applied) {
#ifdef __GLIBC__
	// WHY: a request body, its copies and the response are each one allocation. Above 128 KB glibc maps
	// fresh pages for every one and unmaps them on free, and it shrinks the heap whenever 128 KB at its top
	// is free, so a server pays page faults on every large request for memory it had a moment ago. With the
	// limits raised, a 1 MB JSON body went from 269 to 492 requests a second and a 1 MB upload from 195 to 419.
	// The cost is that up to 128 MB of freed memory stays with the process. Process-wide, like the allocator.
	auto tunables = std::getenv("GLIBC_TUNABLES");
	if (tunables && (strstr(tunables, "mmap_threshold") || strstr(tunables, "trim_threshold"))) {
		applied.push_back("malloc thresholds=<GLIBC_TUNABLES> (WHY: set by the operator)");
		return;
	}
	if (mallopt(M_MMAP_THRESHOLD, 32 * 1024 * 1024) == 1 && mallopt(M_TRIM_THRESHOLD, 128 * 1024 * 1024) == 1 &&
	    mallopt(M_TOP_PAD, 16 * 1024 * 1024) == 1) {
		limits_raised.store(true, std::memory_order_relaxed);
		applied.push_back("malloc mmap_threshold=32MB trim_threshold=128MB top_pad=16MB (WHY: large requests "
		                  "reuse memory without page faults; GLIBC_TUNABLES overrides)");
	}
#else
	(void)applied;
#endif
}

} // namespace duckdb
