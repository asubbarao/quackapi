#include "quackapi_graphql.hpp"

#include <algorithm>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_graphql_schema.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_table_api.hpp"
#include "quackapi_table_routes.hpp"
#include "quackapi_table_shape.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

constexpr idx_t MAX_LIMIT = 100000;

struct GraphqlStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_graphql";

	enum class Action : uint8_t {
		CREATE_TABLES,
		DROP_TABLES,
		CLEAR_TABLES,
		CREATE_ROUTE,
		DROP_ROUTE,
		CREATE_RELATION,
		DROP_RELATION
	};

	Action action = Action::CREATE_TABLES;
	bool or_replace = false;
	vector<QuackapiGraphqlTable> tables;
	//! For the ROUTE actions.
	QuackapiGraphqlRoute route;
	//! For the RELATION actions.
	QuackapiGraphqlRelation relation;

	string ToString() const;
	string Apply(ClientContext &context);

private:
	string CreateTables(QuackapiState &state, Connection &con) const;
	string DropTables(QuackapiState &state) const;
	string CreateRoute(QuackapiState &state, DatabaseInstance &db);
	string CreateRelation(QuackapiState &state, Connection &con);
};

using Action = GraphqlStatement::Action;

string TableList(const vector<QuackapiGraphqlTable> &tables) {
	vector<string> names;
	for (auto &table : tables) {
		names.push_back((table.is_route ? "ROUTE " : "") + table.name + (table.writes.empty() ? "" : " WRITABLE"));
	}
	return QuackapiJoinNames(names);
}

string RouteDescription(const QuackapiGraphqlRoute &route) {
	return route.method + " " + route.path + " FROM " + TableList(route.tables) +
	       (route.require_auth.empty() ? "" : " REQUIRE " + route.require_auth) +
	       (route.require_scope.empty() ? "" : " SCOPE " + QuackapiQuoteLiteral(route.require_scope)) + " LIMIT " +
	       std::to_string(route.limit);
}

string RelationDescription(const QuackapiGraphqlRelation &relation) {
	return relation.name + " ON " + relation.table + " (" + QuackapiJoinNames(relation.columns) + ") REFERENCES " +
	       relation.target + " (" + QuackapiJoinNames(relation.target_columns) + ")" +
	       (relation.inverse.empty() ? "" : " INVERSE " + relation.inverse);
}

string GraphqlStatement::ToString() const {
	switch (action) {
	case Action::CLEAR_TABLES:
		return "DROP GRAPHQL ALL";
	case Action::DROP_ROUTE:
		return "DROP GRAPHQL ROUTE " + route.name;
	case Action::CREATE_ROUTE:
		return "CREATE GRAPHQL ROUTE " + route.name + " " + RouteDescription(route);
	case Action::CREATE_RELATION:
		return "CREATE GRAPHQL RELATION " + RelationDescription(relation);
	case Action::DROP_RELATION:
		return "DROP GRAPHQL RELATION " + relation.name + " ON " + relation.table;
	default:
		return string(action == Action::DROP_TABLES ? "DROP" : "CREATE") + " GRAPHQL FOR " +
		       (tables[0].is_route ? "" : "TABLE ") + TableList(tables);
	}
}

//! A name up to a space, a comma or a parenthesis, or a "quoted" one.
bool ConsumeTableName(string &rest, string &name) {
	auto end = rest.find('(');
	if (rest.empty() || rest[0] == '"' || end == string::npos || rest.find_first_of(" ,") < end) {
		return QuackapiConsumeIdentifier(rest, name) && name.find('\'') == string::npos;
	}
	auto bare = rest.substr(0, end);
	if (!QuackapiConsumeIdentifier(bare, name) || name.find('\'') != string::npos) {
		return false;
	}
	rest = rest.substr(end);
	return true;
}

//! WRITABLE [(CREATE, UPDATE, DELETE)], after the keyword. Changing a whole row is what an update with every column
//! does, so there is no REPLACE.
string ParseWrites(string &rest, vector<QuackapiTableOperation> &writes) {
	const bool listed = !rest.empty() && rest[0] == '(';
	auto replace = [&]() {
		return std::find(writes.begin(), writes.end(), QuackapiTableOperation::REPLACE);
	};
	if (!QuackapiParseTableWrites(rest, writes) || (listed && replace() != writes.end())) {
		return "WRITABLE expects nothing, or any of (CREATE, UPDATE, DELETE)";
	}
	if (!listed) {
		writes.erase(replace());
	}
	return string();
}

//! ROUTE before a name. A table can be called route too, and then nothing that is a name follows.
bool ConsumeRouteKeyword(string &rest) {
	auto after = rest;
	if (!QuackapiConsumeKeyword(after, "ROUTE") || after.empty() || after[0] == ',' || after[0] == '(') {
		return false;
	}
	for (auto keyword : {"WRITABLE", "REQUIRE", "LIMIT", "WITH"}) {
		if (QuackapiStartsWithKeyword(after, keyword)) {
			return false;
		}
	}
	rest = after;
	return true;
}

enum class Listed : uint8_t { TABLES, ROUTES, BOTH };

//! <table> [WRITABLE ...] | ROUTE <route> [, ...], at least one. Returns an error message, or an empty string; `rest`
//! is what follows the list.
string ParseTableList(string &rest, Listed listed, bool allow_writes, vector<QuackapiGraphqlTable> &tables) {
	do {
		QuackapiGraphqlTable table;
		table.is_route = listed == Listed::ROUTES || (listed == Listed::BOTH && ConsumeRouteKeyword(rest));
		if (!ConsumeTableName(rest, table.name)) {
			return string("invalid ") + (table.is_route ? "route" : "table") +
			       " name — use a bare identifier or \"quoted\"\"ident\"";
		}
		if (allow_writes && !table.is_route && QuackapiConsumeKeyword(rest, "WRITABLE")) {
			auto error = ParseWrites(rest, table.writes);
			if (!error.empty()) {
				return error;
			}
		}
		tables.push_back(std::move(table));
		if (rest.empty() || rest[0] != ',') {
			return string();
		}
		rest = QuackapiTrim(rest.substr(1));
	} while (!rest.empty());
	return "trailing comma in the list";
}

bool ParseNumber(const string &text, idx_t maximum, idx_t &number) {
	Value value;
	if (text.empty() || text.find_first_not_of("0123456789") != string::npos ||
	    !QuackapiTryCast(Value(text), LogicalType::UBIGINT, value)) {
		return false;
	}
	number = value.GetValue<uint64_t>();
	return number > 0 && number <= maximum;
}

string ApplyRouteOption(QuackapiGraphqlRoute &route, const string &key, const string &value) {
	if (key == "max_depth") {
		return ParseNumber(value, 100, route.max_depth) ? "" : "max_depth must be between 1 and 100";
	}
	if (key == "max_rows") {
		return ParseNumber(value, 1000000000, route.max_rows) ? "" : "max_rows must be between 1 and 1000000000";
	}
	if (key == "introspection") {
		route.introspection = StringUtil::Lower(value);
		return route.introspection == "true" || route.introspection == "false" ? ""
		                                                                       : "introspection must be true or false";
	}
	return "unknown option \"" + key + "\"; the options are max_depth, max_rows and introspection";
}

//! <name> POST '<path>' FROM <tables> [REQUIRE <auth>] [SCOPE '<scopes>'] [LIMIT <n>] [WITH (...)]
string ParseGraphqlRoute(string &rest, QuackapiGraphqlRoute &route) {
	auto error = QuackapiConsumeName(rest, "CREATE GRAPHQL ROUTE", route.name);
	if (!error.empty()) {
		return error;
	}
	if (rest.empty()) {
		return "CREATE GRAPHQL ROUTE <name> POST '<path>' FROM <table> [, …]";
	}
	route.method = StringUtil::Upper(QuackapiConsumeToken(rest));
	if (route.method != "POST") {
		return "CREATE GRAPHQL ROUTE only supports POST (got " + route.method + "); GET is served as well";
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
	    QuackapiStartsWithKeyword(rest, "LIMIT") || QuackapiStartsWithKeyword(rest, "WITH")) {
		return "CREATE GRAPHQL ROUTE: expected at least one table name";
	}
	error = ParseTableList(rest, Listed::BOTH, true, route.tables);
	QuackapiClausesSeen seen;
	while (error.empty() && !rest.empty()) {
		error = seen.Repeats(rest);
		if (!error.empty()) {
			return error;
		}
		if (QuackapiConsumeKeyword(rest, "REQUIRE")) {
			error = QuackapiConsumeName(rest, "REQUIRE", route.require_auth);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(rest, "SCOPE")) {
			error = QuackapiConsumeScopes(rest, route.require_scope);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(rest, "LIMIT")) {
			if (!ParseNumber(QuackapiConsumeToken(rest), MAX_LIMIT, route.limit)) {
				return "LIMIT must be between 1 and " + std::to_string(MAX_LIMIT);
			}
		} else if (QuackapiConsumeKeyword(rest, "WITH")) {
			error = QuackapiConsumeOptions(
			    rest, [&](const string &key, const string &value) { return ApplyRouteOption(route, key, value); });
		} else {
			return "Unexpected trailing content after GRAPHQL ROUTE: " + rest;
		}
	}
	return error.empty() ? error : "CREATE GRAPHQL ROUTE: " + error;
}

//! <table> (<column> [, ...])
bool ParseColumnsOf(string &rest, string &table, vector<string> &columns) {
	string list;
	if (!ConsumeTableName(rest, table) || !QuackapiConsumeParens(rest, list)) {
		return false;
	}
	while (!list.empty()) {
		string column;
		if (!QuackapiConsumeIdentifier(list, column)) {
			return false;
		}
		columns.push_back(column);
		if (!list.empty()) {
			if (list[0] != ',') {
				return false;
			}
			list = QuackapiTrim(list.substr(1));
			if (list.empty()) {
				return false;
			}
		}
	}
	return !columns.empty();
}

//! <name> ON <table> (<columns>) REFERENCES <table> (<columns>) [INVERSE <name>]
string ParseRelation(string &rest, QuackapiGraphqlRelation &relation) {
	auto error = QuackapiConsumeName(rest, "CREATE GRAPHQL RELATION", relation.name);
	if (!error.empty()) {
		return error;
	}
	if (!QuackapiConsumeKeyword(rest, "ON") || !ParseColumnsOf(rest, relation.table, relation.columns) ||
	    !QuackapiConsumeKeyword(rest, "REFERENCES") ||
	    !ParseColumnsOf(rest, relation.target, relation.target_columns)) {
		return "CREATE GRAPHQL RELATION <name> ON <table> (<columns>) REFERENCES <table> (<columns>) [INVERSE <name>]";
	}
	if (relation.columns.size() != relation.target_columns.size()) {
		return "CREATE GRAPHQL RELATION: both sides need the same number of columns";
	}
	if (QuackapiConsumeKeyword(rest, "INVERSE")) {
		error = QuackapiConsumeName(rest, "INVERSE", relation.inverse);
		if (!error.empty()) {
			return error;
		}
	}
	for (auto &name : {relation.name, relation.inverse}) {
		if (!name.empty() && (!GraphqlIsName(name) || StringUtil::StartsWith(name, "__"))) {
			return "CREATE GRAPHQL RELATION: \"" + name +
			       "\" is not a GraphQL name: letters, digits and _, and not starting with a digit or __";
		}
	}
	return rest.empty() ? string() : "CREATE GRAPHQL RELATION: unexpected trailing content: " + rest;
}

ParserExtensionParseResult GraphqlDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	GraphqlStatement statement;
	string error;
	if (QuackapiConsumeKeyword(rest, "DROP GRAPHQL ALL")) {
		statement.action = Action::CLEAR_TABLES;
		error = rest.empty() ? string() : "DROP GRAPHQL ALL takes no arguments";
	} else if (QuackapiConsumePrefix(rest, "DROP GRAPHQL ROUTE")) {
		statement.action = Action::DROP_ROUTE;
		error = QuackapiConsumeLastName(rest, "DROP GRAPHQL ROUTE", statement.route.name);
	} else if (QuackapiConsumeCreate(rest, "GRAPHQL ROUTE", statement.or_replace)) {
		statement.action = Action::CREATE_ROUTE;
		error = ParseGraphqlRoute(rest, statement.route);
	} else if (QuackapiConsumePrefix(rest, "DROP GRAPHQL RELATION")) {
		statement.action = Action::DROP_RELATION;
		error = QuackapiConsumeName(rest, "DROP GRAPHQL RELATION", statement.relation.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		if (!QuackapiConsumeKeyword(rest, "ON") || !ConsumeTableName(rest, statement.relation.table) || !rest.empty()) {
			error = "DROP GRAPHQL RELATION <name> ON <table>";
		}
	} else if (QuackapiConsumeCreate(rest, "GRAPHQL RELATION", statement.or_replace)) {
		statement.action = Action::CREATE_RELATION;
		error = ParseRelation(rest, statement.relation);
	} else {
		bool drop = false;
		auto listed = Listed::BOTH;
		for (auto kind : {Listed::TABLES, Listed::ROUTES}) {
			const string what = kind == Listed::TABLES ? "GRAPHQL FOR TABLE" : "GRAPHQL FOR ROUTE";
			if (listed == Listed::BOTH) {
				drop = QuackapiConsumePrefix(rest, ("DROP " + what).c_str());
				if (drop || QuackapiConsumeCreate(rest, what.c_str(), statement.or_replace)) {
					listed = kind;
				}
			}
		}
		if (listed == Listed::BOTH) {
			// Not ours — let the core parser (or another extension) handle it.
			return ParserExtensionParseResult();
		}
		statement.action = drop ? Action::DROP_TABLES : Action::CREATE_TABLES;
		error = ParseTableList(rest, listed, !drop, statement.tables);
		if (error.empty() && !rest.empty()) {
			error = "unexpected trailing content: " + rest;
		}
		if (!error.empty()) {
			error = string(drop ? "DROP" : "CREATE") + " GRAPHQL FOR " +
			        (listed == Listed::TABLES ? "TABLE" : "ROUTE") + ": " + error;
		}
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<GraphqlStatement>::Parsed(std::move(statement));
}

//! Checks that the tables exist and take the writes they are given, and spells their names as the catalog does. All of
//! them, before anything is registered.
void CheckTables(Connection &con, const string &statement, vector<QuackapiGraphqlTable> &tables) {
	const auto routes = QuackapiState::Get(*con.context->db).LiveRoutes();
	for (auto &table : tables) {
		if (table.is_route) {
			auto route = std::find_if(routes->begin(), routes->end(), [&](const QuackapiRoute &candidate) {
				return StringUtil::CIEquals(candidate.name, table.name);
			});
			if (route == routes->end()) {
				throw InvalidInputException("%s: route \"%s\" does not exist", statement, table.name);
			}
			table.name = route->name;
			auto problem = QuackapiRouteCallError(*route, "a GraphQL answer");
			if (!problem.empty()) {
				throw InvalidInputException("%s: route \"%s\" cannot be a GraphQL field: %s", statement, table.name,
				                            problem);
			}
			continue;
		}
		QuackapiTableShape shape;
		bool found = false;
		con.context->RunFunctionInTransaction(
		    [&]() { found = QuackapiTryReadTable(*con.context, table.name, string(), shape); });
		if (!found) {
			throw InvalidInputException("%s: table or view \"%s\" not found in schema main", statement, table.name);
		}
		table.name = shape.name;
		if (table.writes.empty()) {
			continue;
		}
		if (shape.is_view) {
			throw InvalidInputException("%s: \"%s\" is a view, which cannot be WRITABLE", statement, table.name);
		}
		if (shape.primary_key.size() != 1) {
			throw InvalidInputException("%s: a mutation changes one row at a time, so a WRITABLE table needs a primary "
			                            "key of one column, and \"%s\" has none",
			                            statement, table.name);
		}
		// Prepares each write, which finds what else a table can refuse.
		QuackapiMakeTableRoutes(con, table.name, "/", shape.primary_key[0], table.writes);
	}
}

string GraphqlStatement::CreateTables(QuackapiState &state, Connection &con) const {
	auto checked = tables;
	const string statement = string("CREATE GRAPHQL FOR ") + (tables[0].is_route ? "ROUTE" : "TABLE");
	CheckTables(con, statement, checked);
	if (!or_replace) {
		// Before any of them is added.
		for (auto &existing : state.Snapshot<QuackapiGraphqlTable>()) {
			for (auto &table : checked) {
				if (existing.name == table.name && existing.is_route == table.is_route) {
					state.Add(table, false);
				}
			}
		}
	}
	for (auto &table : checked) {
		state.Add(table, or_replace);
	}
	return "GraphQL registered: " + TableList(checked) + " (allowlist mode on POST /graphql)";
}

string GraphqlStatement::DropTables(QuackapiState &state) const {
	vector<string> dropped;
	vector<string> missing;
	for (auto &table : tables) {
		const auto count = state.DropWhere<QuackapiGraphqlTable>([&](const QuackapiGraphqlTable &other) {
			return QuackapiSameName(other.name, table.name) && other.is_route == table.is_route;
		});
		(count > 0 ? dropped : missing).push_back(table.name);
	}
	if (dropped.empty()) {
		const string kind = tables[0].is_route ? "route" : "table";
		throw InvalidInputException("DROP GRAPHQL FOR %s: no matching registered %ss", StringUtil::Upper(kind), kind);
	}
	auto message = "GraphQL unregistered: " + QuackapiJoinNames(dropped);
	if (state.Snapshot<QuackapiGraphqlTable>().empty()) {
		message += " (allowlist empty → catalog closed)";
	}
	if (!missing.empty()) {
		message += "; not registered: " + QuackapiJoinNames(missing);
	}
	return message;
}

string GraphqlStatement::CreateRoute(QuackapiState &state, DatabaseInstance &db) {
	QuackapiCheckConnection check(db, route.require_auth);
	CheckTables(*check, "CREATE GRAPHQL ROUTE", route.tables);
	QuackapiAuth auth;
	if (!route.require_auth.empty() && !state.GetAuth(route.require_auth, auth)) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE: auth scheme \"%s\" does not exist", route.require_auth);
	}
	if (route.require_auth.empty() && !route.require_scope.empty()) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE: SCOPE needs REQUIRE <auth>");
	}
	state.Add(route, or_replace);
	return "GraphQL route " + route.name + ": " + RouteDescription(route);
}

static bool IsTextLike(const LogicalType &type) {
	return QuackapiIsText(type) || type.id() == LogicalTypeId::ENUM;
}

string GraphqlStatement::CreateRelation(QuackapiState &state, Connection &con) {
	vector<LogicalType> types, target_types;
	Connection tenant(*con.context->db);
	QuackapiEnterTenant(tenant, QuackapiExampleTenantDatabase(*con.context->db));
	auto check = [&](string &table, vector<string> &columns, vector<LogicalType> &column_types) {
		QuackapiTableShape shape;
		bool found = false;
		// A table that only the tenants have is in none of the shared databases.
		for (auto &connection : {&con, &tenant}) {
			connection->context->RunFunctionInTransaction(
			    [&]() { found = found || QuackapiTryReadTable(*connection->context, table, string(), shape); });
		}
		if (!found) {
			throw InvalidInputException("CREATE GRAPHQL RELATION: table or view \"%s\" not found in schema main",
			                            table);
		}
		table = shape.name;
		for (auto &column : columns) {
			auto entry = shape.FindKey(column);
			if (!entry) {
				throw InvalidInputException("CREATE GRAPHQL RELATION: \"%s\" has no column \"%s\"", table, column);
			}
			if (!QuackapiIsComparable(entry->type)) {
				throw InvalidInputException("CREATE GRAPHQL RELATION: \"%s\" of \"%s\" is a %s, which cannot be a key",
				                            entry->name, table, entry->type.ToString());
			}
			column = entry->name;
			column_types.push_back(entry->type);
		}
	};
	check(relation.table, relation.columns, types);
	check(relation.target, relation.target_columns, target_types);
	for (idx_t i = 0; i < types.size() && i < target_types.size(); i++) {
		auto &type = types[i];
		auto &target = target_types[i];
		const bool alike = type == target || (type.IsNumeric() && target.IsNumeric()) ||
		                   (type.IsTemporal() && target.IsTemporal()) || (IsTextLike(type) && IsTextLike(target));
		if (!alike) {
			throw InvalidInputException(
			    "CREATE GRAPHQL RELATION: \"%s\" is a %s and \"%s\" is a %s, which are never equal",
			    relation.columns[i], type.ToString(), relation.target_columns[i], target.ToString());
		}
	}
	state.Add(relation, or_replace);
	return "GraphQL relation " + RelationDescription(relation);
}

string GraphqlStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	switch (action) {
	case Action::CLEAR_TABLES:
		state.DropWhere<QuackapiGraphqlTable>([](const QuackapiGraphqlTable &) { return true; });
		return "GraphQL allowlist cleared (catalog closed)";
	case Action::CREATE_ROUTE:
		return CreateRoute(state, *context.db);
	case Action::DROP_ROUTE:
		if (!state.Drop<QuackapiGraphqlRoute>(route.name)) {
			throw InvalidInputException("GraphQL route \"%s\" does not exist", route.name);
		}
		return "Dropped GraphQL route " + route.name;
	case Action::CREATE_TABLES:
		return CreateTables(state, *QuackapiCheckConnection(*context.db));
	case Action::DROP_TABLES:
		return DropTables(state);
	case Action::CREATE_RELATION:
		return CreateRelation(state, *QuackapiCheckConnection(*context.db));
	case Action::DROP_RELATION:
		if (state.DropWhere<QuackapiGraphqlRelation>([&](const QuackapiGraphqlRelation &other) {
			    return StringUtil::CIEquals(other.table, relation.table) && other.name == relation.name;
		    }) == 0) {
			throw InvalidInputException("GraphQL relation \"%s\" on \"%s\" does not exist", relation.name,
			                            relation.table);
		}
		return "Dropped GraphQL relation " + relation.name + " ON " + relation.table;
	}
	throw InternalException("Unknown GraphQL statement");
}

Value WritesValue(const vector<QuackapiTableOperation> &writes) {
	vector<Value> names;
	for (auto write : writes) {
		names.emplace_back(write == QuackapiTableOperation::CREATE   ? "CREATE"
		                   : write == QuackapiTableOperation::UPDATE ? "UPDATE"
		                                                             : "DELETE");
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(names));
}

//! quackapi_graphql_tables(): the allowlist, or one row with the mode when none is in force.
vector<vector<Value>> SnapshotGraphqlTableEntries(ClientContext &context, const vector<Value> &) {
	auto tables = QuackapiState::Get(*context.db).Snapshot<QuackapiGraphqlTable>();
	if (GraphqlAllowsAll(context)) {
		return {{Value("open"), Value(), Value(), Value()}};
	}
	if (tables.empty()) {
		return {{Value("disabled"), Value(), Value(), Value()}};
	}
	vector<vector<Value>> entries;
	for (auto &table : tables) {
		if (table.is_route) {
			entries.push_back({Value("allowlist"), Value(), Value(), Value(table.name)});
		} else {
			entries.push_back({Value("allowlist"), Value(table.name), WritesValue(table.writes), Value()});
		}
	}
	return entries;
}

} // namespace

ParserExtension GraphqlDdlParserExtension() {
	return QuackapiStatement<GraphqlStatement>::Extension<GraphqlDdlParse>();
}

void RegisterQuackapiGraphql(ExtensionLoader &loader) {
	const auto TEXTS = LogicalType::LIST(LogicalType::VARCHAR);
	QuackapiRegister(loader, QuackapiListing<vector<Value>>::Function(
	                             "quackapi_graphql_tables", {},
	                             {{"mode", LogicalType::VARCHAR},
	                              {"table_name", LogicalType::VARCHAR},
	                              {"writes", TEXTS},
	                              {"route_name", LogicalType::VARCHAR}},
	                             SnapshotGraphqlTableEntries, [](const vector<Value> &entry) { return entry; }));
	QuackapiRegister(loader, QuackapiListing<QuackapiGraphqlRelation>::Function(
	                             "quackapi_graphql_relations", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"table_name", LogicalType::VARCHAR},
	                              {"columns", TEXTS},
	                              {"referenced_table", LogicalType::VARCHAR},
	                              {"referenced_columns", TEXTS},
	                              {"inverse", LogicalType::VARCHAR}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).Snapshot<QuackapiGraphqlRelation>();
	                             },
	                             [](const QuackapiGraphqlRelation &relation) -> vector<Value> {
		                             return {Value(relation.name),
		                                     Value(relation.table),
		                                     QuackapiTextList(relation.columns),
		                                     Value(relation.target),
		                                     QuackapiTextList(relation.target_columns),
		                                     relation.inverse.empty() ? Value() : Value(relation.inverse)};
	                             }));
	QuackapiRegister(
	    loader, QuackapiListing<QuackapiGraphqlRoute>::Function(
	                "quackapi_graphql_routes", {},
	                {{"name", LogicalType::VARCHAR},
	                 {"method", LogicalType::VARCHAR},
	                 {"path", LogicalType::VARCHAR},
	                 {"tables", TEXTS},
	                 {"require_auth", LogicalType::VARCHAR},
	                 {"limit", LogicalType::BIGINT},
	                 {"writable_tables", TEXTS},
	                 {"max_depth", LogicalType::BIGINT},
	                 {"max_rows", LogicalType::BIGINT},
	                 {"introspection", LogicalType::BOOLEAN},
	                 {"routes", TEXTS},
	                 {"require_scope", LogicalType::VARCHAR}},
	                [](ClientContext &context, const vector<Value> &) {
		                return QuackapiState::Get(*context.db).Snapshot<QuackapiGraphqlRoute>();
	                },
	                [](const QuackapiGraphqlRoute &route) -> vector<Value> {
		                vector<string> tables, writable, routes;
		                for (auto &table : route.tables) {
			                (table.is_route ? routes : tables).push_back(table.name);
			                if (!table.writes.empty()) {
				                writable.push_back(table.name);
			                }
		                }
		                // NULL where the global setting decides.
		                auto number = [](idx_t value) {
			                return value == 0 ? Value() : Value::BIGINT(NumericCast<int64_t>(value));
		                };
		                return {Value(route.name),
		                        Value(route.method),
		                        Value(route.path),
		                        QuackapiTextList(tables),
		                        route.require_auth.empty() ? Value() : Value(route.require_auth),
		                        number(route.limit),
		                        QuackapiTextList(writable),
		                        number(route.max_depth),
		                        number(route.max_rows),
		                        route.introspection.empty() ? Value() : Value::BOOLEAN(route.introspection == "true"),
		                        QuackapiTextList(routes),
		                        route.require_scope.empty() ? Value() : Value(route.require_scope)};
	                }));

	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(
	    "quackapi_graphql_allow_all",
	    "Show every table of schema main on /graphql, read-only, without CREATE GRAPHQL FOR TABLE",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption("quackapi_graphql_max_depth", "How deep the fields of a GraphQL query may nest",
	                          LogicalType::UBIGINT, Value::UBIGINT(10));
	config.AddExtensionOption("quackapi_graphql_max_rows",
	                          "The most rows a GraphQL query may ask for, counting every list at its limit",
	                          LogicalType::UBIGINT, Value::UBIGINT(100000));
	config.AddExtensionOption("quackapi_graphql_introspection",
	                          "Whether GraphQL endpoints answer __schema and __type and serve their schema",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
}

} // namespace duckdb
