#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include <cstdint>

namespace duckdb {

//! Stops glibc from handing request-sized memory back to the kernel after every request. Adds what it did to `applied`.
void QuackapiKeepFreedMemory(vector<string> &applied);
//! Call when a request or its answer took a megabyte or more.
void QuackapiNoteLargeRequest();
//! Starts handing freed memory back to the system once large requests have stopped. Call it about once a second.
void QuackapiReturnFreedMemory();
//! A worker thread's part in that: call it between requests. `seen` is the thread's own, and starts at 0.
void QuackapiReturnThreadMemory(uint64_t &seen);

} // namespace duckdb
