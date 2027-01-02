#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_api_keys.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_table_api.hpp"
#include "quackapi_table_routes.hpp"
#include "quackapi_table_shape.hpp"
#include "quackapi_tenant.hpp"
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

//! The write operations as WRITABLE (...) names them, in the order their routes are made.
struct WriteOperation {
	const char *name;
	QuackapiTableOperation operation;
};

const WriteOperation WRITE_OPERATIONS[] = {{"CREATE", QuackapiTableOperation::CREATE},
                                           {"REPLACE", QuackapiTableOperation::REPLACE},
                                           {"UPDATE", QuackapiTableOperation::UPDATE},
                                           {"DELETE", QuackapiTableOperation::REMOVE}};

struct TableApiStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_table_api";

	bool drop = false;
	bool or_replace = false;
	string table;
	string base_path; // empty => default '/<table>'
	string key = "id";
	vector<QuackapiTableOperation> writes; // empty => read-only
	string require_auth;
	string read_scope;
	string write_scope;
	string group_name;

	string ToString() const {
		return (drop ? "DROP API FOR TABLE " : "CREATE API FOR TABLE ") + table;
	}
	string Apply(ClientContext &context);
};

//! Grammar:
//!   CREATE [OR REPLACE] API FOR TABLE <table> [AT '<base>'] [KEY '<column>']
//!     [WRITABLE [(CREATE, REPLACE, UPDATE, DELETE)]] [REQUIRE <auth>]
//!     [SCOPE '<scopes>'] [READ SCOPE '<scopes>'] [WRITE SCOPE '<scopes>'] [[IN] GROUP <group>]
//!   DROP API FOR TABLE <table>
ParserExtensionParseResult TableApiParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	TableApiStatement statement;
	statement.drop = QuackapiConsumePrefix(rest, "DROP API FOR TABLE");
	if (!statement.drop && !QuackapiConsumeCreate(rest, "API FOR TABLE", statement.or_replace)) {
		// Not ours — let the core parser (or another extension) handle it.
		return ParserExtensionParseResult();
	}

	// <table>: bare ident OR "quoted""ident" (SQL standard). Quoted form is
	// required when the name embeds double-quotes so the statement splitter
	// sees balanced quotes.
	const string clause = statement.drop ? "DROP API FOR TABLE" : "CREATE API FOR TABLE";
	const bool quoted = StringUtil::StartsWith(rest, "\"");
	auto name_error = QuackapiConsumeName(rest, clause, statement.table);
	if (!name_error.empty()) {
		return ParserExtensionParseResult(name_error);
	}
	// A quoted name may hold a dot of its own.
	const auto dot = quoted ? (StringUtil::StartsWith(rest, ".") ? idx_t(0) : string::npos) : statement.table.find('.');
	if (dot != string::npos) {
		return ParserExtensionParseResult(
		    clause + " works on tables and views of the schema main in the database in use, so it takes a name without "
		             "a schema. For a table elsewhere, make a view of it in main: a view can be read, not written");
	}
	if (statement.table.find('\'') != string::npos) {
		return ParserExtensionParseResult("CREATE API FOR TABLE: invalid table name");
	}
	if (statement.drop) {
		return rest.empty() ? QuackapiStatement<TableApiStatement>::Parsed(std::move(statement))
		                    : ParserExtensionParseResult("DROP API FOR TABLE expects a table name and nothing else");
	}

	// Optional clauses in any order.
	QuackapiClausesSeen seen;
	while (!rest.empty()) {
		auto repeated = seen.Repeats(rest);
		if (!repeated.empty()) {
			return ParserExtensionParseResult("CREATE API FOR TABLE: " + repeated);
		}
		if (QuackapiConsumePrefix(rest, "AT")) {
			if (!QuackapiConsumeQuoted(rest, statement.base_path) || statement.base_path.empty() ||
			    statement.base_path[0] != '/') {
				return ParserExtensionParseResult("CREATE API FOR TABLE: AT expects a quoted '/path'");
			}
		} else if (QuackapiConsumePrefix(rest, "KEY")) {
			if (!QuackapiConsumeQuoted(rest, statement.key) || statement.key.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: KEY expects a quoted 'column'");
			}
		} else if (QuackapiConsumeKeyword(rest, "WRITABLE")) {
			if (!QuackapiParseTableWrites(rest, statement.writes)) {
				return ParserExtensionParseResult(
				    "CREATE API FOR TABLE: WRITABLE expects nothing, or any of (CREATE, REPLACE, UPDATE, DELETE)");
			}
		} else if (QuackapiConsumePrefix(rest, "REQUIRE")) {
			auto error = QuackapiConsumeName(rest, "REQUIRE", statement.require_auth);
			if (!error.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: " + error);
			}
		} else if (QuackapiConsumePrefix(rest, "SCOPE")) {
			string scopes;
			auto error = QuackapiConsumeScopes(rest, scopes);
			if (!error.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: " + error);
			}
			statement.read_scope = QuackapiNormalizeScopes(statement.read_scope + " " + scopes);
			statement.write_scope = QuackapiNormalizeScopes(statement.write_scope + " " + scopes);
		} else if (QuackapiConsumePrefix(rest, "READ SCOPE")) {
			auto error = QuackapiConsumeScopes(rest, statement.read_scope);
			if (!error.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: " + error);
			}
		} else if (QuackapiConsumePrefix(rest, "WRITE SCOPE")) {
			auto error = QuackapiConsumeScopes(rest, statement.write_scope);
			if (!error.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: " + error);
			}
		} else if (QuackapiConsumePrefix(rest, "GROUP") || QuackapiConsumePrefix(rest, "IN GROUP")) {
			auto error = QuackapiConsumeName(rest, "GROUP", statement.group_name);
			if (!error.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: " + error);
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
	if (drop) {
		auto dropped = state.DropTableApi(table);
		if (dropped == 0) {
			throw InvalidInputException("Table \"%s\" has no API", table);
		}
		return StringUtil::Format("Dropped API for %s: %d routes", table, dropped);
	}

	QuackapiAuth auth;
	if (!require_auth.empty() && !state.GetAuth(require_auth, auth)) {
		throw InvalidInputException("Auth \"%s\" does not exist", require_auth);
	}

	auto scheme = require_auth;
	QuackapiGroup group;
	if (scheme.empty() && !group_name.empty() && state.GetGroup(group_name, group)) {
		scheme = group.require_auth;
	}
	if (StringUtil::StartsWith(StringUtil::Lower(key), "claims_")) {
		// The path parameter would have the name under which a policy reads the caller's claims.
		throw InvalidInputException(
		    "CREATE API FOR TABLE: \"%s\" cannot be the key, because $%s is a claim of the caller", key, key);
	}
	QuackapiCheckConnection check(*context.db, scheme);
	auto &con = *check;
	// The routes are named after the table as the catalog spells it. A table that is not there is reported below.
	con.context->RunFunctionInTransaction([&]() {
		QuackapiTableShape shape;
		if (QuackapiTryReadTable(*con.context, table, key, shape)) {
			table = shape.name;
		}
	});
	auto base = base_path.empty() ? ("/" + table) : base_path;
	// Normalize: no trailing slash (except the root itself).
	while (base.size() > 1 && base.back() == '/') {
		base.pop_back();
	}
	auto routes = QuackapiMakeTableRoutes(con, table, base == "/" ? string() : base, key, writes);
	string message;
	for (auto &route : routes) {
		if (route.pattern.empty()) {
			route.pattern = "/";
		}
		route.require_auth = require_auth;
		route.require_scope = route.method == "GET" ? read_scope : write_scope;
		route.group_name = group_name;
		if (!route.group_name.empty()) {
			QuackapiJoinGroup(state, route);
		}
		message += (message.empty() ? "" : ", ") + route.method + " " + route.pattern;
	}
	state.AddTableApi(table, routes, or_replace);
	return "API for " + table + ": " + message;
}

} // namespace

bool QuackapiParseTableWrites(string &rest, vector<QuackapiTableOperation> &writes) {
	string list = "CREATE,REPLACE,UPDATE,DELETE";
	if (!rest.empty() && rest[0] == '(' && !QuackapiConsumeParens(rest, list)) {
		return false;
	}
	case_insensitive_set_t names;
	for (auto &item : StringUtil::Split(list, ',')) {
		names.insert(QuackapiTrim(item));
	}
	writes.clear();
	for (auto &write : WRITE_OPERATIONS) {
		if (names.erase(write.name) > 0) {
			writes.push_back(write.operation);
		}
	}
	return names.empty() && !writes.empty();
}

ParserExtension TableApiDdlParserExtension() {
	return QuackapiStatement<TableApiStatement>::Extension<TableApiParse>();
}

} // namespace duckdb
