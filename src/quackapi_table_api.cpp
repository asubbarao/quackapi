#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_table_api.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! Path/query param names must be safe bare identifiers ($name).
bool IsSafeParamName(const string &name) {
	if (name.empty()) {
		return false;
	}
	for (char c : name) {
		if (!(StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) || c == '_')) {
			return false;
		}
	}
	// leading digit is fine for path captures; DuckDB named params accept it
	return true;
}

struct TableApiStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_table_api";

	bool or_replace = false;
	string table;
	string base_path; // empty => default '/<table>'
	string key = "id";

	string ToString() const {
		return "CREATE API FOR TABLE " + table;
	}
	string Apply(ClientContext &context);
};

//! Grammar:
//!   CREATE [OR REPLACE] API FOR TABLE <table> [AT '<base>'] [KEY '<column>']
ParserExtensionParseResult TableApiParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	TableApiStatement statement;
	if (!QuackapiConsumeCreate(rest, "API FOR TABLE", statement.or_replace)) {
		// Not ours — let the core parser (or another extension) handle it.
		return ParserExtensionParseResult();
	}

	// <table>: bare ident OR "quoted""ident" (SQL standard). Quoted form is
	// required when the name embeds double-quotes so the statement splitter
	// sees balanced quotes.
	if (!QuackapiConsumeIdentifier(rest, statement.table)) {
		return ParserExtensionParseResult(
		    "CREATE API FOR TABLE: invalid table name — use a bare identifier or \"quoted\"\"ident\"");
	}
	if (statement.table.find('\'') != string::npos) {
		return ParserExtensionParseResult("CREATE API FOR TABLE: invalid table name");
	}

	// Optional clauses in any order: AT '<base>', KEY '<column>'
	while (!rest.empty()) {
		if (QuackapiConsumePrefix(rest, "AT")) {
			if (!QuackapiConsumeQuoted(rest, statement.base_path) || statement.base_path.empty() ||
			    statement.base_path[0] != '/') {
				return ParserExtensionParseResult("CREATE API FOR TABLE: AT expects a quoted '/path'");
			}
		} else if (QuackapiConsumePrefix(rest, "KEY")) {
			if (!QuackapiConsumeQuoted(rest, statement.key) || statement.key.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: KEY expects a quoted 'column'");
			}
		} else {
			return ParserExtensionParseResult("CREATE API FOR TABLE: unexpected clause \"" + rest + "\"");
		}
	}

	// KEY is also the path-param / $name — must be a safe bare identifier.
	if (!IsSafeParamName(statement.key)) {
		return ParserExtensionParseResult(
		    "CREATE API FOR TABLE: KEY must be a bare identifier (letters, digits, underscore)");
	}
	return QuackapiStatement<TableApiStatement>::Parsed(std::move(statement));
}

string TableApiStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);

	auto base = base_path.empty() ? ("/" + table) : base_path;
	// Normalize: no trailing slash (except the root itself).
	while (base.size() > 1 && base.back() == '/') {
		base.pop_back();
	}
	auto quoted_table = QuackapiQuoteIdentifier(table);
	auto quoted_key = QuackapiQuoteIdentifier(key);

	// GET <base>  -> list
	QuackapiRoute list_route;
	list_route.name = table + "_list";
	list_route.method = "GET";
	list_route.pattern = base;
	list_route.handler_sql =
	    "SELECT * FROM " + quoted_table + " ORDER BY " + quoted_key + " LIMIT $limit OFFSET $offset";
	QuackapiParamSpec limit;
	limit.name = "limit";
	limit.type_name = "INTEGER";
	limit.has_default = true;
	limit.default_raw = "100";
	limit.has_ge = true;
	limit.ge = Value::INTEGER(1);
	limit.has_le = true;
	limit.le = Value::INTEGER(1000);
	QuackapiParamSpec offset;
	offset.name = "offset";
	offset.type_name = "BIGINT";
	offset.has_default = true;
	offset.default_raw = "0";
	offset.has_ge = true;
	offset.ge = Value::INTEGER(0);
	list_route.params = {limit, offset};
	list_route.status = 200;

	// GET <base>/:<key>  -> by key
	QuackapiRoute get_route;
	get_route.name = table + "_get";
	get_route.method = "GET";
	get_route.pattern = base + "/:" + key;
	get_route.handler_sql = "SELECT * FROM " + quoted_table + " WHERE " + quoted_key + " = $" + key;
	get_route.status = 200;

	// Validate handlers before mutating the registry (CREATE ROUTE parity) so a
	// missing table cannot leave list/get routes that 500 on first request.
	{
		Connection con(*context.db);
		auto prepared_list = con.Prepare(list_route.handler_sql);
		if (prepared_list->HasError()) {
			throw InvalidInputException("Invalid handler SQL for API table \"%s\": %s", table,
			                            prepared_list->GetError());
		}
		auto prepared_get = con.Prepare(get_route.handler_sql);
		if (prepared_get->HasError()) {
			throw InvalidInputException("Invalid handler SQL for API table \"%s\": %s", table,
			                            prepared_get->GetError());
		}
	}

	state.AddRoutes({list_route, get_route}, or_replace);

	return StringUtil::Format("API for %s: GET %s, GET %s/:%s", table, base, base, key);
}

} // namespace

ParserExtension TableApiDdlParserExtension() {
	return QuackapiStatement<TableApiStatement>::Extension<TableApiParse>();
}

} // namespace duckdb
