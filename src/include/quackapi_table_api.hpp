#pragma once

#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

//! `CREATE [OR REPLACE] API FOR TABLE <table> [AT '<base_path>'] [KEY '<column>']
//!    [WRITABLE [(CREATE, REPLACE, UPDATE, DELETE)]] [REQUIRE <auth>] [GROUP <group>]`
//! `DROP API FOR TABLE <table>`
//!
//! `<table>` is a bare identifier or a SQL double-quoted identifier
//! (`"weird""name"` for a name that embeds `"`). KEY must be a bare identifier
//! (letters/digits/underscore) because it becomes the path param `$key`.
//!
//! Generates a list and a get-by-key route, and with WRITABLE also create, replace, update and delete. See
//! quackapi_table_routes.hpp for what they do. base_path defaults to '/<table>', key defaults to 'id'. The routes are
//! ordinary registry rows, so `quackapi_routes()` shows them and `DROP ROUTE` removes them individually.
class TableApiDdlParserExtension : public ParserExtension {
public:
	TableApiDdlParserExtension();
};

} // namespace duckdb
