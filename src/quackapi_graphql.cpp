#include "quackapi_graphql.hpp"

#include <algorithm>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

namespace {

string GraphqlError(const string &message) {
	return "{\"errors\":[{\"message\":\"" + QuackapiJsonEscape(message) + "\"}]}";
}

bool IsGraphqlNameStart(char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
bool IsGraphqlNameCont(char c) {
	return IsGraphqlNameStart(c) || (c >= '0' && c <= '9');
}

void SkipWs(const string &s, idx_t &i) {
	while (i < s.size()) {
		char c = s[i];
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',') {
			// GraphQL allows commas as insignificant separators.
			i++;
			continue;
		}
		// Line comments: # … EOL
		if (c == '#') {
			while (i < s.size() && s[i] != '\n') {
				i++;
			}
			continue;
		}
		break;
	}
}

bool MatchChar(const string &s, idx_t &i, char expected) {
	SkipWs(s, i);
	if (i < s.size() && s[i] == expected) {
		i++;
		return true;
	}
	return false;
}

bool ReadName(const string &s, idx_t &i, string &out) {
	SkipWs(s, i);
	if (i >= s.size() || !IsGraphqlNameStart(s[i])) {
		return false;
	}
	idx_t start = i;
	i++;
	while (i < s.size() && IsGraphqlNameCont(s[i])) {
		i++;
	}
	out = s.substr(start, i - start);
	return true;
}

struct GraphqlField {
	string name;
	vector<string> columns; // empty = invalid for v0 (need selection set)
};

struct GraphqlDocument {
	vector<GraphqlField> roots;
	string error;
};

bool ContainsGraphqlName(const vector<string> &names, const string &name) {
	for (auto &existing : names) {
		if (existing == name) {
			return true;
		}
	}
	return false;
}

//! Parse only: [query [Name]] { Field { Name+ }+ }
//! Field must have a nested selection set of leaf column names (no deeper nest).
GraphqlDocument ParseThinGraphql(const string &doc) {
	GraphqlDocument out;
	if (doc.size() > QUACKAPI_GRAPHQL_MAX_DOCUMENT_BYTES) {
		out.error = "GraphQL document exceeds the 64 KiB limit";
		return out;
	}
	idx_t i = 0;
	SkipWs(doc, i);
	if (i >= doc.size()) {
		out.error = "empty GraphQL document";
		return out;
	}

	// Optional operation: query [Name]
	string first;
	idx_t save = i;
	if (ReadName(doc, i, first)) {
		if (first == "query") {
			// Optional operation name — skip one Name if present.
			string op_name;
			idx_t before = i;
			if (ReadName(doc, i, op_name)) {
				// If next significant char is '{', op_name was the operation name.
				// If we mis-consumed a field name (no op name, bare `{ field {…} }`
				// after a mistaken "query" keyword path), we only enter this branch
				// when the keyword was literally "query".
				SkipWs(doc, i);
				if (i < doc.size() && doc[i] == '{') {
					// op_name was optional name — fine, leave i at '{'
				} else {
					// Not a selection set after the name — treat as error.
					out.error = "expected selection set '{' after query";
					return out;
				}
			} else {
				i = before;
			}
		} else if (first == "mutation" || first == "subscription") {
			out.error = "mutations and subscriptions are not supported in GraphQL v0";
			return out;
		} else {
			// Leading name without 'query' keyword — not valid unless we rewind
			// and expect '{'. Rewind: document must start with '{'.
			i = save;
		}
	}

	if (!MatchChar(doc, i, '{')) {
		out.error = "expected selection set '{'";
		return out;
	}

	while (true) {
		SkipWs(doc, i);
		if (i < doc.size() && doc[i] == '}') {
			i++;
			break;
		}
		string field_name;
		if (!ReadName(doc, i, field_name)) {
			out.error = "expected field name in root selection set";
			return out;
		}
		if (field_name == "__schema" || field_name == "__type") {
			out.error = "introspection fields are not supported in v0; use GET /graphql/schema";
			return out;
		}
		if (!MatchChar(doc, i, '{')) {
			out.error = "v0 requires a column selection set: { " + field_name + " { col1 col2 } }";
			return out;
		}
		GraphqlField field;
		field.name = field_name;
		while (true) {
			SkipWs(doc, i);
			if (i < doc.size() && doc[i] == '}') {
				i++;
				break;
			}
			string col;
			if (!ReadName(doc, i, col)) {
				out.error = "expected column name inside " + field_name;
				return out;
			}
			// No nested selection under columns in v0.
			SkipWs(doc, i);
			if (i < doc.size() && doc[i] == '{') {
				out.error = "nested selections are not supported in GraphQL v0";
				return out;
			}
			if (i < doc.size() && doc[i] == '(') {
				out.error = "field arguments are not supported in GraphQL v0";
				return out;
			}
			if (ContainsGraphqlName(field.columns, col)) {
				out.error = "duplicate column '" + col + "' in " + field_name;
				return out;
			}
			field.columns.push_back(col);
			if (field.columns.size() > QUACKAPI_GRAPHQL_MAX_COLUMNS_PER_FIELD) {
				out.error = "selection for " + field_name + " exceeds the column limit";
				return out;
			}
		}
		if (field.columns.empty()) {
			out.error = "selection set for " + field_name + " must list at least one column";
			return out;
		}
		for (auto &existing : out.roots) {
			if (existing.name == field.name) {
				out.error = "duplicate root field '" + field.name + "' is not supported in GraphQL v0";
				return out;
			}
		}
		out.roots.push_back(std::move(field));
		if (out.roots.size() > QUACKAPI_GRAPHQL_MAX_ROOT_FIELDS) {
			out.error = "GraphQL document exceeds the root-field limit";
			return out;
		}
		idx_t total_fields = 0;
		for (auto &root : out.roots) {
			total_fields += root.columns.size();
		}
		if (total_fields > QUACKAPI_GRAPHQL_MAX_TOTAL_FIELDS) {
			out.error = "GraphQL document exceeds the total-field limit";
			return out;
		}
	}

	SkipWs(doc, i);
	if (i < doc.size()) {
		out.error = "unexpected trailing content after selection set";
		return out;
	}
	if (out.roots.empty()) {
		out.error = "selection set is empty";
		return out;
	}
	return out;
}

struct GraphqlCatalogObject {
	string database_name;
	string schema_name;
	string object_name;
	vector<string> columns;
};

//! Built-in GraphQL is deliberately scoped to the current database's main
//! schema. The catalog identity is kept with every object and reused in the
//! generated SELECT, so an attached catalog or a same-named temporary object
//! cannot be selected after validation.
bool LoadGraphqlCatalog(Connection &con, unordered_map<string, GraphqlCatalogObject> &objects, string &err) {
	objects.clear();
	auto res = con.Query(
	    "WITH objects AS ("
	    "  SELECT database_name, schema_name, table_name AS object_name FROM duckdb_tables() "
	    "  WHERE database_name = current_database() AND schema_name = 'main' AND NOT internal AND NOT temporary "
	    "  UNION ALL "
	    "  SELECT database_name, schema_name, view_name AS object_name FROM duckdb_views() "
	    "  WHERE database_name = current_database() AND schema_name = 'main' AND NOT internal AND NOT temporary"
	    "), cols AS ("
	    "  SELECT database_name, schema_name, table_name, column_name, column_index FROM duckdb_columns() "
	    "  WHERE database_name = current_database() AND schema_name = 'main' AND NOT internal"
	    ") "
	    "SELECT o.database_name, o.schema_name, o.object_name, "
	    "       coalesce(list(c.column_name ORDER BY c.column_index), []) AS columns "
	    "FROM objects o LEFT JOIN cols c "
	    "  ON c.database_name = o.database_name AND c.schema_name = o.schema_name AND c.table_name = o.object_name "
	    "GROUP BY ALL ORDER BY o.object_name");
	if (res->HasError()) {
		err = res->GetError();
		return false;
	}
	while (true) {
		auto chunk = res->Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			GraphqlCatalogObject object;
			object.database_name = chunk->GetValue(0, row).ToString();
			object.schema_name = chunk->GetValue(1, row).ToString();
			object.object_name = chunk->GetValue(2, row).ToString();
			auto cols = chunk->GetValue(3, row);
			if (!cols.IsNull() && cols.type().id() == LogicalTypeId::LIST) {
				for (auto &column : ListValue::GetChildren(cols)) {
					if (!column.IsNull()) {
						object.columns.push_back(column.ToString());
					}
				}
			}
			objects.emplace(object.object_name, std::move(object));
		}
	}
	return true;
}

bool TableExists(Connection &con, const string &table) {
	unordered_map<string, GraphqlCatalogObject> objects;
	string err;
	return LoadGraphqlCatalog(con, objects, err) && objects.find(table) != objects.end();
}

bool ColumnExists(Connection &con, const string &table, const string &column) {
	unordered_map<string, GraphqlCatalogObject> objects;
	string err;
	if (!LoadGraphqlCatalog(con, objects, err)) {
		return false;
	}
	auto object = objects.find(table);
	return object != objects.end() && ContainsGraphqlName(object->second.columns, column);
}

string QuoteGraphqlObject(const GraphqlCatalogObject &object) {
	return QuackapiQuoteIdentifier(object.database_name) + "." + QuackapiQuoteIdentifier(object.schema_name) + "." +
	       QuackapiQuoteIdentifier(object.object_name);
}

bool GraphqlLegacyOpenEnabled(Connection &con) {
	auto result = con.Query("SELECT current_setting('quackapi_graphql_allow_all')");
	if (result->HasError()) {
		return false;
	}
	auto chunk = result->Fetch();
	if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) {
		return false;
	}
	return StringUtil::Lower(chunk->GetValue(0, 0).ToString()) == "true";
}

//! Execute a prevalidated source SELECT as a JSON array. Claims are only bound
//! to named parameters generated by the policy rewriter; GraphQL input never
//! becomes SQL text other than quoted catalog identifiers from the snapshot.
string SelectTableJson(Connection &con, const string &source_sql, const vector<string> &columns,
                       const GraphqlExecOptions &options, string &err) {
	string select_list;
	for (idx_t c = 0; c < columns.size(); c++) {
		if (c > 0) {
			select_list += ", ";
		}
		select_list += QuackapiQuoteIdentifier(columns[c]);
	}
	// Build json_object('col', "col", …) so types follow DuckDB → JSON.
	string json_obj = "json_object(";
	for (idx_t c = 0; c < columns.size(); c++) {
		if (c > 0) {
			json_obj += ", ";
		}
		json_obj += "'" + StringUtil::Replace(columns[c], "'", "''") + "', " + QuackapiQuoteIdentifier(columns[c]);
	}
	json_obj += ")";

	string sql =
	    "SELECT coalesce(json_group_array(" + json_obj + "), '[]'::JSON)::VARCHAR FROM (" + source_sql + ") _gql";
	QuackapiQueryDeadline deadline(con, options.query_timeout_ms);
	auto prepared = con.Prepare(sql);
	if (prepared->HasError()) {
		err = prepared->GetError();
		return {};
	}
	identifier_map_t<BoundParameterData> values;
	for (auto &entry : prepared->GetNamedParameterMap()) {
		auto param = entry.first.GetIdentifierName();
		if (!StringUtil::StartsWith(StringUtil::Lower(param), "claims_")) {
			err = "unexpected parameter in GraphQL query";
			return {};
		}
		string claim_name = param.substr(7);
		if (!options.claims) {
			values[Identifier(param)] = BoundParameterData(Value());
			continue;
		}
		auto claim = options.claims->find(claim_name);
		values[Identifier(param)] =
		    claim == options.claims->end() ? BoundParameterData(Value()) : BoundParameterData(Value(claim->second));
	}
	auto res = prepared->Execute(values);
	if (res->HasError()) {
		err = deadline.Expired() ? "query deadline exceeded" : res->GetError();
		return {};
	}
	auto chunk = res->Fetch();
	if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) {
		return "[]";
	}
	auto json = chunk->GetValue(0, 0).ToString();
	if (json.size() > options.max_response_bytes) {
		err = "GraphQL response exceeds configured byte limit";
		return {};
	}
	return json;
}

//===--------------------------------------------------------------------===//
// CREATE / DROP GRAPHQL FOR TABLE (allowlist for built-in /graphql)
//===--------------------------------------------------------------------===//

//! CREATE / DROP GRAPHQL FOR TABLE, DROP GRAPHQL ALL, CREATE / DROP GRAPHQL ROUTE.
struct GraphqlStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_graphql";

	enum class Action : uint8_t { CREATE_TABLES, DROP_TABLES, CLEAR_TABLES, CREATE_ROUTE, DROP_ROUTE };

	Action action = Action::CREATE_TABLES;
	bool or_replace = false;
	vector<string> tables;
	//! For the ROUTE actions. The other actions leave it empty.
	QuackapiGraphqlRoute route;

	string ToString() const;
	string Apply(ClientContext &context);

private:
	string CreateTables(QuackapiState &state, Connection &con) const;
	string DropTables(QuackapiState &state) const;
	string CreateRoute(QuackapiState &state, Connection &con);
};

using GraphqlAction = GraphqlStatement::Action;

string RouteDescription(const QuackapiGraphqlRoute &route) {
	return route.method + " " + route.path + " FROM " + QuackapiJoinNames(route.tables) +
	       (route.require_auth.empty() ? "" : " REQUIRE " + route.require_auth) +
	       (route.require_scope.empty() ? "" : " SCOPE " + QuackapiQuoteLiteral(route.require_scope)) + " LIMIT " +
	       std::to_string(route.limit);
}

string GraphqlStatement::ToString() const {
	switch (action) {
	case Action::CLEAR_TABLES:
		return "DROP GRAPHQL ALL";
	case Action::DROP_ROUTE:
		return "DROP GRAPHQL ROUTE " + route.name;
	case Action::CREATE_ROUTE:
		return "CREATE GRAPHQL ROUTE " + route.name + " " + RouteDescription(route);
	default:
		return string(action == Action::DROP_TABLES ? "DROP" : "CREATE") + " GRAPHQL FOR TABLE " +
		       QuackapiJoinNames(tables);
	}
}

//! <table> [, <table> ...], at least one. Returns an error message, or an empty string; `rest` is what follows the
//! list.
string ParseTableList(string &rest, vector<string> &tables) {
	do {
		string name;
		if (!QuackapiConsumeIdentifier(rest, name)) {
			return "invalid table name — use a bare identifier or \"quoted\"\"ident\"";
		}
		if (name.find('\'') != string::npos) {
			return "invalid table name";
		}
		tables.push_back(name);
		if (rest.empty() || rest[0] != ',') {
			return string();
		}
		rest = QuackapiTrim(rest.substr(1));
	} while (!rest.empty());
	return "trailing comma in table list";
}

//! <name> POST '<path>' FROM <tables> [REQUIRE <auth>] [SCOPE '<scopes>'] [LIMIT <n>]
string ParseGraphqlRoute(string &rest, QuackapiGraphqlRoute &route) {
	route.name = QuackapiConsumeToken(rest);
	if (rest.empty()) {
		return "CREATE GRAPHQL ROUTE <name> POST '<path>' FROM <table> [, …]";
	}
	route.method = StringUtil::Upper(QuackapiConsumeToken(rest));
	if (route.method != "POST") {
		return "CREATE GRAPHQL ROUTE only supports POST in v0 (got " + route.method + ")";
	}
	if (!QuackapiConsumeQuoted(rest, route.path)) {
		return "Expected quoted '<path>' after POST";
	}
	if (route.path.empty() || route.path[0] != '/') {
		return "GraphQL route path must be absolute (start with '/')";
	}
	if (!QuackapiConsumeKeyword(rest, "FROM")) {
		return "Expected FROM <table> [, …] after path";
	}
	if (rest.empty() || QuackapiStartsWithKeyword(rest, "REQUIRE") || QuackapiStartsWithKeyword(rest, "SCOPE") ||
	    QuackapiStartsWithKeyword(rest, "LIMIT")) {
		return "CREATE GRAPHQL ROUTE: expected at least one table name";
	}
	auto error = ParseTableList(rest, route.tables);
	if (!error.empty()) {
		return "CREATE GRAPHQL ROUTE: " + error;
	}
	while (!rest.empty()) {
		if (QuackapiConsumeKeyword(rest, "REQUIRE")) {
			route.require_auth = QuackapiConsumeToken(rest);
			if (route.require_auth.empty()) {
				return "REQUIRE expects an auth name";
			}
		} else if (QuackapiConsumeKeyword(rest, "SCOPE")) {
			error = QuackapiConsumeScopes(rest, route.require_scope);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(rest, "LIMIT")) {
			auto token = QuackapiConsumeToken(rest);
			Value limit;
			if (token.empty() || token.find_first_not_of("0123456789") != string::npos ||
			    !QuackapiTryCast(Value(token), LogicalType::UBIGINT, limit)) {
				return "LIMIT expects a positive integer";
			}
			route.limit = limit.GetValue<uint64_t>();
			if (route.limit == 0 || route.limit > 100000) {
				return "LIMIT must be between 1 and 100000";
			}
		} else {
			return "Unexpected trailing content after GRAPHQL ROUTE: " + rest;
		}
	}
	return string();
}

//! Grammar:
//!   CREATE [OR REPLACE] GRAPHQL FOR TABLE <table> [, <table> ...]
//!   DROP GRAPHQL FOR TABLE <table> [, <table> ...]
//!   DROP GRAPHQL ALL
//!   CREATE [OR REPLACE] GRAPHQL ROUTE <name> POST '<path>' FROM <tables>
//!        [REQUIRE <auth>] [LIMIT <n>]
//!   DROP GRAPHQL ROUTE <name>
ParserExtensionParseResult GraphqlDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	GraphqlStatement statement;
	string error;
	if (QuackapiConsumeKeyword(rest, "DROP GRAPHQL ALL")) {
		statement.action = GraphqlAction::CLEAR_TABLES;
		error = rest.empty() ? string() : "DROP GRAPHQL ALL takes no arguments";
	} else if (QuackapiConsumePrefix(rest, "DROP GRAPHQL ROUTE")) {
		statement.action = GraphqlAction::DROP_ROUTE;
		statement.route.name = rest;
		error = QuackapiIsSingleName(rest) ? string() : "DROP GRAPHQL ROUTE expects a single route name";
	} else if (QuackapiConsumeCreate(rest, "GRAPHQL ROUTE", statement.or_replace)) {
		statement.action = GraphqlAction::CREATE_ROUTE;
		error = ParseGraphqlRoute(rest, statement.route);
	} else if (QuackapiConsumePrefix(rest, "DROP GRAPHQL FOR TABLE")) {
		statement.action = GraphqlAction::DROP_TABLES;
		error = ParseTableList(rest, statement.tables);
		if (error.empty() && !rest.empty()) {
			error = "unexpected trailing content after table list";
		}
		error = error.empty() ? error : "DROP GRAPHQL FOR TABLE: " + error;
	} else if (QuackapiConsumeCreate(rest, "GRAPHQL FOR TABLE", statement.or_replace)) {
		statement.action = GraphqlAction::CREATE_TABLES;
		error = ParseTableList(rest, statement.tables);
		if (error.empty() && !rest.empty()) {
			error = "unexpected trailing content after table list";
		}
		error = error.empty() ? error : "CREATE GRAPHQL FOR TABLE: " + error;
	} else {
		// Not ours — let the core parser (or another extension) handle it.
		return ParserExtensionParseResult();
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<GraphqlStatement>::Parsed(std::move(statement));
}

string GraphqlStatement::CreateTables(QuackapiState &state, Connection &con) const {
	// Validate the full table list before mutating so a mid-list miss/duplicate
	// cannot half-apply earlier names (CREATE GRAPHQL ROUTE already does this).
	for (auto &table : tables) {
		if (!TableExists(con, table)) {
			throw InvalidInputException("CREATE GRAPHQL FOR TABLE: table or view \"%s\" not found in schema main",
			                            table);
		}
	}
	if (!or_replace) {
		auto existing = state.SnapshotGraphqlTables();
		for (auto &table : tables) {
			if (ContainsGraphqlName(existing, table)) {
				throw InvalidInputException(
				    "GraphQL table \"%s\" already registered — use CREATE OR REPLACE GRAPHQL FOR TABLE", table);
			}
		}
	}
	for (auto &table : tables) {
		state.AddGraphqlTable(table, or_replace);
	}
	return "GraphQL registered: " + QuackapiJoinNames(tables) + " (allowlist mode on POST /graphql)";
}

string GraphqlStatement::DropTables(QuackapiState &state) const {
	vector<string> dropped;
	vector<string> missing;
	for (auto &table : tables) {
		(state.DropGraphqlTable(table) ? dropped : missing).push_back(table);
	}
	if (dropped.empty()) {
		throw InvalidInputException("DROP GRAPHQL FOR TABLE: no matching registered tables");
	}
	auto message = "GraphQL unregistered: " + QuackapiJoinNames(dropped);
	if (state.SnapshotGraphqlTables().empty()) {
		message += " (allowlist empty → catalog closed)";
	}
	if (!missing.empty()) {
		message += "; not registered: " + QuackapiJoinNames(missing);
	}
	return message;
}

string GraphqlStatement::CreateRoute(QuackapiState &state, Connection &con) {
	QuackapiEnterExampleTenant(con, route.require_auth);
	for (auto &table : route.tables) {
		if (!TableExists(con, table)) {
			throw InvalidInputException("CREATE GRAPHQL ROUTE: table or view \"%s\" not found in schema main", table);
		}
	}
	QuackapiAuth auth;
	if (!route.require_auth.empty() && !state.GetAuth(route.require_auth, auth)) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE: auth scheme \"%s\" does not exist", route.require_auth);
	}
	if (route.require_auth.empty() && !route.require_scope.empty()) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE: SCOPE needs REQUIRE <auth>");
	}
	state.AddGraphqlRoute(route, or_replace);
	return "GraphQL route " + route.name + ": " + RouteDescription(route);
}

string GraphqlStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	Connection con(*context.db);
	switch (action) {
	case Action::CLEAR_TABLES:
		state.ClearGraphqlTables();
		return "GraphQL allowlist cleared (catalog closed)";
	case Action::CREATE_ROUTE:
		return CreateRoute(state, con);
	case Action::DROP_ROUTE:
		if (!state.DropGraphqlRoute(route.name)) {
			throw InvalidInputException("GraphQL route \"%s\" does not exist", route.name);
		}
		return "Dropped GraphQL route " + route.name;
	case Action::CREATE_TABLES:
		return CreateTables(state, con);
	case Action::DROP_TABLES:
		return DropTables(state);
	}
	throw InternalException("Unknown GraphQL statement");
}

//! quackapi_graphql_tables(): the allowlist, or one row with the mode when none is in force.
vector<vector<Value>> SnapshotGraphqlTableEntries(ClientContext &context, const vector<Value> &) {
	Connection con(*context.db);
	auto tables = QuackapiState::Get(*context.db).SnapshotGraphqlTables();
	if (GraphqlLegacyOpenEnabled(con)) {
		return {{Value("open"), Value()}};
	}
	if (tables.empty()) {
		return {{Value("disabled"), Value()}};
	}
	vector<vector<Value>> entries;
	for (auto &table : tables) {
		entries.push_back({Value("allowlist"), Value(table)});
	}
	return entries;
}

} // namespace

bool GraphqlExtractQuery(DatabaseInstance &db, const string &raw_body, string &query_out, string &error_json) {
	if (raw_body.empty()) {
		error_json = GraphqlError("request body is empty; expected JSON {\"query\":\"...\"}");
		return false;
	}
	if (!QuackapiIsValidUtf8(raw_body)) {
		error_json = GraphqlError("invalid JSON body");
		return false;
	}
	Connection con(db);
	auto res = con.Query("SELECT CASE"
	                     "  WHEN TRY_CAST(? AS JSON) IS NULL THEN NULL"
	                     "  WHEN json_type(?::JSON) != 'OBJECT' THEN NULL"
	                     "  ELSE json_extract_string(?::JSON, '$.query')"
	                     " END",
	                     Value(raw_body), Value(raw_body), Value(raw_body));
	if (res->HasError()) {
		error_json = GraphqlError("invalid JSON body");
		return false;
	}
	auto chunk = res->Fetch();
	if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) {
		error_json = GraphqlError("JSON body must be an object with a non-null \"query\" string");
		return false;
	}
	query_out = chunk->GetValue(0, 0).ToString();
	if (query_out.empty()) {
		error_json = GraphqlError("\"query\" must be a non-empty string");
		return false;
	}
	return true;
}

string ExecuteGraphqlQuery(DatabaseInstance &db, const string &query, const GraphqlExecOptions &options) {
	auto doc = ParseThinGraphql(query);
	if (!doc.error.empty()) {
		return GraphqlError(doc.error);
	}
	idx_t limit = options.limit;
	if (limit == 0) {
		limit = QUACKAPI_GRAPHQL_DEFAULT_LIMIT;
	}
	limit = std::min(limit, QUACKAPI_GRAPHQL_MAX_TOTAL_ROWS / doc.roots.size());

	auto &state = QuackapiState::Get(db);
	const bool route_mode = options.allowed_tables != nullptr;
	Connection con(db);
	QuackapiSetNesting(con, options.nesting);
	QuackapiEnterTenant(con, options.tenant_database);
	const bool legacy_open = !route_mode && GraphqlLegacyOpenEnabled(con);
	const auto global_tables = state.SnapshotGraphqlTables();
	const bool global_allowlist = !route_mode && !legacy_open;
	unordered_map<string, GraphqlCatalogObject> catalog;
	string catalog_error;
	QuackapiQueryDeadline catalog_deadline(con, options.query_timeout_ms);
	if (!LoadGraphqlCatalog(con, catalog, catalog_error)) {
		return GraphqlError("schema catalog query failed: " + catalog_error);
	}
	if (catalog_deadline.Expired()) {
		return GraphqlError("schema catalog query deadline exceeded");
	}
	string data = "{";
	bool first = true;
	for (auto &field : doc.roots) {
		if (route_mode) {
			if (!ContainsGraphqlName(*options.allowed_tables, field.name)) {
				return GraphqlError("table '" + field.name +
				                    "' is not on this GraphQL route — CREATE GRAPHQL ROUTE … FROM " + field.name);
			}
		} else if (global_allowlist && !ContainsGraphqlName(global_tables, field.name)) {
			return GraphqlError("table '" + field.name + "' is not registered for GraphQL — CREATE GRAPHQL FOR TABLE " +
			                    field.name);
		}
		auto object = catalog.find(field.name);
		if (object == catalog.end()) {
			return GraphqlError("unknown table '" + field.name + "' (main schema catalog only)");
		}
		for (auto &col : field.columns) {
			if (!ContainsGraphqlName(object->second.columns, col)) {
				return GraphqlError("unknown column '" + col + "' on table '" + field.name + "'");
			}
		}
		string source_sql = "SELECT ";
		for (idx_t c = 0; c < field.columns.size(); c++) {
			if (c > 0) {
				source_sql += ", ";
			}
			source_sql += QuackapiQuoteIdentifier(field.columns[c]);
		}
		source_sql += " FROM " + QuoteGraphqlObject(object->second) + " LIMIT " + std::to_string(limit);
		bool deny_unauthenticated = false;
		string policy_error;
		source_sql = RewriteHandlerWithPolicies(db, source_sql, options.authenticated, deny_unauthenticated,
		                                        policy_error, options.tenant_database);
		if (deny_unauthenticated || !policy_error.empty()) {
			return GraphqlError("access denied by table policy");
		}
		string err;
		string rows_json = SelectTableJson(con, source_sql, field.columns, options, err);
		if (!err.empty()) {
			return GraphqlError("query failed for '" + field.name + "': " + err);
		}
		if (!first) {
			data += ",";
		}
		first = false;
		data += "\"" + QuackapiJsonEscape(field.name) + "\":" + rows_json;
		if (data.size() > options.max_response_bytes) {
			return GraphqlError("GraphQL response exceeds configured byte limit");
		}
	}
	data += "}";
	return "{\"data\":" + data + "}";
}

string GraphqlSchemaNote() {
	return "GraphQL v0 catalog-only schema. Full __schema introspection not implemented. "
	       "CREATE GRAPHQL FOR TABLE registers an allowlist for POST /graphql; empty = closed. "
	       "SET GLOBAL quackapi_graphql_allow_all = true restores legacy open catalog mode. "
	       "CREATE GRAPHQL ROUTE mounts named paths with per-route tables.";
}

string BuildGraphqlSchema(DatabaseInstance &db, const GraphqlExecOptions &options) {
	Connection con(db);
	QuackapiEnterTenant(con, options.tenant_database);
	auto &state = QuackapiState::Get(db);
	const bool route_mode = options.allowed_tables != nullptr;
	const bool legacy_open = !route_mode && GraphqlLegacyOpenEnabled(con);
	const bool allowlist = !route_mode && !legacy_open;
	vector<string> allowed;
	if (route_mode) {
		allowed = *options.allowed_tables;
	} else if (allowlist) {
		allowed = state.SnapshotGraphqlTables();
	}

	unordered_map<string, GraphqlCatalogObject> catalog;
	string catalog_error;
	QuackapiQueryDeadline catalog_deadline(con, options.query_timeout_ms);
	if (!LoadGraphqlCatalog(con, catalog, catalog_error)) {
		return GraphqlError("schema catalog query failed: " + catalog_error);
	}
	if (catalog_deadline.Expired()) {
		return GraphqlError("schema catalog query deadline exceeded");
	}

	string mode;
	if (route_mode) {
		mode = options.mode.empty() ? "route" : options.mode;
	} else {
		mode = legacy_open ? "open" : (allowed.empty() ? "disabled" : "allowlist");
	}

	string body = "{\"mode\":\"" + mode + "\"";
	if (route_mode && !options.route_name.empty()) {
		body += ",\"route\":\"" + QuackapiJsonEscape(options.route_name) + "\"";
	}
	body += ",\"tables\":{";
	bool first_table = true;
	vector<string> names;
	for (auto &entry : catalog) {
		names.push_back(entry.first);
	}
	std::sort(names.begin(), names.end());
	for (auto &table : names) {
		if ((route_mode || allowlist) && !ContainsGraphqlName(allowed, table)) {
			continue;
		}
		// Schema discovery follows the same policy gate as execution. A public
		// GraphQL endpoint must not reveal a protected table or view name.
		if (!options.authenticated &&
		    HandlerTouchesPoliciedTable(db, "SELECT * FROM " + QuoteGraphqlObject(catalog[table]),
		                                options.tenant_database)) {
			continue;
		}
		if (!first_table) {
			body += ",";
		}
		first_table = false;
		body += "\"" + QuackapiJsonEscape(table) + "\":[";
		for (idx_t c = 0; c < catalog[table].columns.size(); c++) {
			if (c > 0) {
				body += ",";
			}
			body += "\"" + QuackapiJsonEscape(catalog[table].columns[c]) + "\"";
		}
		body += "]";
		if (body.size() > options.max_response_bytes) {
			return GraphqlError("GraphQL response exceeds configured byte limit");
		}
	}
	body += "},\"note\":\"" + QuackapiJsonEscape(GraphqlSchemaNote()) + "\"}";
	return body;
}

ParserExtension GraphqlDdlParserExtension() {
	return QuackapiStatement<GraphqlStatement>::Extension<GraphqlDdlParse>();
}

void RegisterQuackapiGraphqlFunctions(ExtensionLoader &loader) {
	loader.RegisterFunction(QuackapiListing<vector<Value>>::Function(
	    "quackapi_graphql_tables", {}, {{"mode", LogicalType::VARCHAR}, {"table_name", LogicalType::VARCHAR}},
	    SnapshotGraphqlTableEntries, [](const vector<Value> &entry) { return entry; }));
	loader.RegisterFunction(QuackapiListing<QuackapiGraphqlRoute>::Function(
	    "quackapi_graphql_routes", {},
	    {{"name", LogicalType::VARCHAR},
	     {"method", LogicalType::VARCHAR},
	     {"path", LogicalType::VARCHAR},
	     {"tables", LogicalType::LIST(LogicalType::VARCHAR)},
	     {"require_auth", LogicalType::VARCHAR},
	     {"limit", LogicalType::BIGINT},
	     {"require_scope", LogicalType::VARCHAR}},
	    [](ClientContext &context, const vector<Value> &) {
		    return QuackapiState::Get(*context.db).SnapshotGraphqlRoutes();
	    },
	    [](const QuackapiGraphqlRoute &route) -> vector<Value> {
		    vector<Value> tables(route.tables.begin(), route.tables.end());
		    return {Value(route.name),
		            Value(route.method),
		            Value(route.path),
		            Value::LIST(LogicalType::VARCHAR, std::move(tables)),
		            route.require_auth.empty() ? Value() : Value(route.require_auth),
		            Value::BIGINT(NumericCast<int64_t>(route.limit)),
		            route.require_scope.empty() ? Value() : Value(route.require_scope)};
	    }));
}

} // namespace duckdb
