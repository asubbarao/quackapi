#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {
class ClientContext;
class DatabaseInstance;

//! One statement registered via CREATE HOOK, run once for each server that starts or stops.
struct QuackapiHook {
	string name;
	bool on_stop = false;
	//! One statement; $host, $port and $url bind to the server's.
	string sql;
};

//! Runs the ON START hooks in the order they were created. Throws at the first that fails. Does nothing for a server
//! that a hook starts itself.
void QuackapiRunStartHooks(ClientContext &context, const string &host, int port);
//! Runs the ON STOP hooks, the newest first. A failure is written to stderr and does not stop the others.
void QuackapiRunStopHooks(DatabaseInstance &db, const string &host, int port);

//! Parser extension for CREATE [OR REPLACE] / DROP HOOK.
ParserExtension HookDdlParserExtension();
//! quackapi_hooks()
TableFunction GetQuackapiHooksFunction();

} // namespace duckdb
