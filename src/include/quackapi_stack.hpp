#pragma once

#include <functional>

namespace duckdb {

//! Whether this thread has too little stack left to answer a request in process. Each request that a handler sends to
//! the server it runs in takes some 80 KB, and DuckDB's threads have 512 KB on macOS and 1 MB on Windows.
bool QuackapiStackRunsLow();

//! Runs the work on a thread with 8 MB of stack and waits for it. What it throws is thrown here.
void QuackapiRunOnNewStack(const std::function<void()> &work);

} // namespace duckdb
