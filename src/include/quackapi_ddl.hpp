#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

class QuackapiState;
class DatabaseInstance;
struct QuackapiGroup;
struct QuackapiRoute;
struct QuackapiStaticFolder;
struct QuackapiStream;

//! Give a route, stream or static folder its group's path prefix, and the group's auth, scopes, tags and CORS where it
//! has none of its own. Throws when group_name is not a group.
void QuackapiJoinGroup(QuackapiState &state, QuackapiRoute &route);
void QuackapiJoinGroup(QuackapiState &state, QuackapiStream &stream);
void QuackapiJoinGroup(QuackapiState &state, QuackapiStaticFolder &folder);

//! The same for a member that knows what it declared itself (`own`), when the group has changed.
void QuackapiApplyGroup(const QuackapiGroup &group, QuackapiRoute &route);
void QuackapiApplyGroup(const QuackapiGroup &group, QuackapiStream &stream);
void QuackapiApplyGroup(const QuackapiGroup &group, QuackapiStaticFolder &folder);

//! Throws when a route's clauses do not go with its path or its sign-in, both of which its group may bring.
void QuackapiCheckRouteAccess(DatabaseInstance &db, const QuackapiRoute &route);

//! CREATE [OR REPLACE] ROUTE / DROP ROUTE syntax.
ParserExtension RouteDdlParserExtension();

//! CREATE [OR REPLACE] GROUP / DROP GROUP syntax (route groups / APIRouter).
ParserExtension GroupDdlParserExtension();

TableFunction GetQuackapiGroupsFunction();

} // namespace duckdb
