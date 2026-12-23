#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

class QuackapiState;
struct QuackapiRoute;

//! Give a route its group's path prefix, and the group's auth and tags where it has none of its own.
//! Throws when route.group_name is not a group.
void QuackapiJoinGroup(QuackapiState &state, QuackapiRoute &route);

//! CREATE [OR REPLACE] ROUTE / DROP ROUTE syntax.
ParserExtension RouteDdlParserExtension();

//! CREATE [OR REPLACE] GROUP / DROP GROUP syntax (route groups / APIRouter).
ParserExtension GroupDdlParserExtension();

TableFunction GetQuackapiGroupsFunction();

} // namespace duckdb
