#pragma once

namespace duckdb {
class ClientContext;

//! In DuckDB's shell, ends all servers and jobs before the shell takes its own state down. Every bind of every
//! connection reads that state (ShellPostBind in DuckDB's shell_extension.cpp), so a handler that is still running
//! when the shell exits or opens another file would crash the process. Call it for each server that starts. Other
//! programs have no such state, and may close the connection that called quackapi_serve() and go on serving.
void QuackapiStopWithShell(ClientContext &context);

} // namespace duckdb
