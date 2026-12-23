#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

//! CREATE [OR REPLACE] ROUTE / DROP ROUTE syntax.
ParserExtension RouteDdlParserExtension();

//! CREATE [OR REPLACE] GROUP / DROP GROUP syntax (route groups / APIRouter).
ParserExtension GroupDdlParserExtension();

TableFunction GetQuackapiGroupsFunction();

} // namespace duckdb
