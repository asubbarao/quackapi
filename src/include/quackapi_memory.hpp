#pragma once

#include <cstdint>

namespace duckdb {

//! Call when a request or its answer took a megabyte or more.
void QuackapiNoteLargeRequest();
//! Starts handing freed memory back to the system once large requests have stopped. Call it about once a second.
void QuackapiReturnFreedMemory();
//! A worker thread's part in that: call it between requests. `seen` is the thread's own, and starts at 0.
void QuackapiReturnThreadMemory(uint64_t &seen);

} // namespace duckdb
