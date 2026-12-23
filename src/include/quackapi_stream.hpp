#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

//! CREATE [OR REPLACE] STREAM / DROP STREAM syntax.
//! Grammar:
//!   CREATE [OR REPLACE] STREAM <name> GET | WS '<path>'
//!     [WITH (interval='1s'|1000)] [REQUIRE <auth>] [GROUP <group> | IN GROUP <group>]
//!     AS <select>
//!   DROP STREAM <name>
//!
//! GET serves Server-Sent Events, WS a WebSocket. Authentication and BEFORE
//! middleware run before either opens.
class StreamDdlParserExtension : public ParserExtension {
public:
	StreamDdlParserExtension();
};

TableFunction GetApplyStreamFunction();

//! Register quackapi_streams() inspection table function.
void RegisterQuackapiStreamFunctions(ExtensionLoader &loader);

} // namespace duckdb
