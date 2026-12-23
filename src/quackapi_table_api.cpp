#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_state.hpp"
#include "quackapi_table_api.hpp"
#include "quackapi_table_routes.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! A quoted '<value>' token starting at rest[0]. Returns the inner value and
//! advances `rest` past the closing quote. Throws a parse-style error via the
//! bool return (false) on a missing/unterminated quote.
bool ParseQuoted(string &rest, string &out) {
	rest = QuackapiTrim(rest);
	if (rest.empty() || rest[0] != '\'') {
		return false;
	}
	auto close = rest.find('\'', 1);
	if (close == string::npos) {
		return false;
	}
	out = rest.substr(1, close - 1);
	rest = QuackapiTrim(rest.substr(close + 1));
	return true;
}

//! Parse a SQL identifier: bare token OR double-quoted with "" escapes.
//! Bare tokens must not contain '"' (those need proper "quoting") so the
//! statement splitter / shell never sees an unbalanced double-quote.
bool ParseIdent(string &rest, string &out) {
	rest = QuackapiTrim(rest);
	if (rest.empty()) {
		return false;
	}
	if (rest[0] == '"') {
		string result;
		idx_t i = 1;
		while (i < rest.size()) {
			if (rest[i] == '"') {
				if (i + 1 < rest.size() && rest[i + 1] == '"') {
					result += '"';
					i += 2;
					continue;
				}
				out = result;
				rest = QuackapiTrim(rest.substr(i + 1));
				return !out.empty();
			}
			result += rest[i];
			i++;
		}
		return false; // unterminated
	}
	// Bare identifier: up to whitespace. Reject embedded double-quotes so callers
	// use standard "quoted""idents" (balanced for the shell / statement splitter).
	auto space = rest.find(' ');
	string tok = space == string::npos ? rest : rest.substr(0, space);
	if (tok.empty() || tok.find('"') != string::npos) {
		return false;
	}
	out = tok;
	rest = space == string::npos ? string() : QuackapiTrim(rest.substr(space));
	return true;
}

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

//! WRITABLE, or WRITABLE (CREATE, REPLACE, UPDATE, DELETE) with any of the four. `rest` starts after the keyword.
bool ParseWrites(string &rest, string &writes) {
	rest = QuackapiTrim(rest);
	string list = "CREATE,REPLACE,UPDATE,DELETE";
	if (!rest.empty() && rest[0] == '(') {
		auto close = rest.find(')');
		if (close == string::npos) {
			return false;
		}
		list = StringUtil::Upper(rest.substr(1, close - 1));
		rest = QuackapiTrim(rest.substr(close + 1));
	}
	writes.clear();
	for (auto &item : StringUtil::Split(list, ',')) {
		auto name = QuackapiTrim(item);
		bool known = false;
		for (auto &write : WRITE_OPERATIONS) {
			known = known || name == write.name;
		}
		if (!known) {
			return false;
		}
		writes += (writes.empty() ? "" : ",") + name;
	}
	return !writes.empty();
}

//! Parsed CREATE API FOR TABLE, carried from parse to plan.
struct TableApiParseData : public ParserExtensionParseData {
	bool drop = false;
	bool or_replace = false;
	string table;
	string base_path; // empty => default '/<table>'
	string key = "id";
	string writes; // comma-separated names from WRITE_OPERATIONS; empty => read-only
	string require_auth;
	string group_name;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto copy = make_uniq<TableApiParseData>();
		copy->drop = drop;
		copy->or_replace = or_replace;
		copy->table = table;
		copy->base_path = base_path;
		copy->key = key;
		copy->writes = writes;
		copy->require_auth = require_auth;
		copy->group_name = group_name;
		return std::move(copy);
	}
	string ToString() const override {
		return (drop ? "DROP API FOR TABLE " : "CREATE API FOR TABLE ") + table;
	}
};

//! Grammar:
//!   CREATE [OR REPLACE] API FOR TABLE <table> [AT '<base>'] [KEY '<column>']
//!     [WRITABLE [(CREATE, REPLACE, UPDATE, DELETE)]] [REQUIRE <auth>] [[IN] GROUP <group>]
//!   DROP API FOR TABLE <table>
ParserExtensionParseResult TableApiParse(ParserExtensionInfo *, const string &query) {
	auto q = QuackapiTrim(query);
	auto upper = StringUtil::Upper(q);

	bool or_replace = false;
	bool drop = false;
	idx_t pos;
	if (StringUtil::StartsWith(upper, "CREATE API FOR TABLE ")) {
		pos = 21;
	} else if (StringUtil::StartsWith(upper, "CREATE OR REPLACE API FOR TABLE ")) {
		pos = 32;
		or_replace = true;
	} else if (StringUtil::StartsWith(upper, "DROP API FOR TABLE ")) {
		pos = 19;
		drop = true;
	} else {
		// Not ours — let the core parser (or another extension) handle it.
		return ParserExtensionParseResult();
	}

	auto rest = QuackapiTrim(q.substr(pos));
	if (rest.empty()) {
		return ParserExtensionParseResult("CREATE API FOR TABLE expects a table name");
	}

	// <table>: bare ident OR "quoted""ident" (SQL standard). Quoted form is
	// required when the name embeds double-quotes so the statement splitter
	// sees balanced quotes.
	auto data = make_uniq<TableApiParseData>();
	data->drop = drop;
	data->or_replace = or_replace;
	if (!ParseIdent(rest, data->table)) {
		return ParserExtensionParseResult(
		    "CREATE API FOR TABLE: invalid table name — use a bare identifier or \"quoted\"\"ident\"");
	}
	if (data->table.find('\'') != string::npos) {
		return ParserExtensionParseResult("CREATE API FOR TABLE: invalid table name");
	}

	if (drop) {
		return rest.empty() ? ParserExtensionParseResult(std::move(data))
		                    : ParserExtensionParseResult("DROP API FOR TABLE expects a table name and nothing else");
	}

	// Optional clauses in any order.
	while (!rest.empty()) {
		auto rest_upper = StringUtil::Upper(rest);
		if (StringUtil::StartsWith(rest_upper, "AT ")) {
			rest = rest.substr(3);
			if (!ParseQuoted(rest, data->base_path) || data->base_path.empty() || data->base_path[0] != '/') {
				return ParserExtensionParseResult("CREATE API FOR TABLE: AT expects a quoted '/path'");
			}
		} else if (StringUtil::StartsWith(rest_upper, "KEY ")) {
			rest = rest.substr(4);
			if (!ParseQuoted(rest, data->key) || data->key.empty()) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: KEY expects a quoted 'column'");
			}
		} else if (rest_upper == "WRITABLE" || StringUtil::StartsWith(rest_upper, "WRITABLE ") ||
		           StringUtil::StartsWith(rest_upper, "WRITABLE(")) {
			rest = rest.substr(8);
			if (!ParseWrites(rest, data->writes)) {
				return ParserExtensionParseResult(
				    "CREATE API FOR TABLE: WRITABLE expects nothing, or any of (CREATE, REPLACE, UPDATE, DELETE)");
			}
		} else if (StringUtil::StartsWith(rest_upper, "REQUIRE ")) {
			rest = rest.substr(8);
			if (!ParseIdent(rest, data->require_auth)) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: REQUIRE expects an auth name");
			}
		} else if (StringUtil::StartsWith(rest_upper, "GROUP ") || StringUtil::StartsWith(rest_upper, "IN GROUP ")) {
			rest = rest.substr(rest_upper[0] == 'I' ? 9 : 6);
			if (!ParseIdent(rest, data->group_name)) {
				return ParserExtensionParseResult("CREATE API FOR TABLE: GROUP expects a group name");
			}
		} else {
			return ParserExtensionParseResult("CREATE API FOR TABLE: unexpected clause \"" + rest + "\"");
		}
	}

	// KEY is also the path-param / $name — must be a safe bare identifier.
	if (!IsSafeParamName(data->key)) {
		return ParserExtensionParseResult(
		    "CREATE API FOR TABLE: KEY must be a bare identifier (letters, digits, underscore)");
	}

	return ParserExtensionParseResult(std::move(data));
}

struct ApplyApiBindData : public TableFunctionData {
	bool drop = false;
	bool or_replace = false;
	string table;
	string base_path;
	string key;
	string writes;
	string require_auth;
	string group_name;
	bool finished = false;
};

unique_ptr<FunctionData> ApplyApiBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                      vector<Identifier> &names) {
	auto bind_data = make_uniq<ApplyApiBindData>();
	bind_data->or_replace = input.inputs[0].GetValue<bool>();
	bind_data->table = input.inputs[1].GetValue<string>();
	bind_data->base_path = input.inputs[2].GetValue<string>();
	bind_data->key = input.inputs[3].GetValue<string>();
	bind_data->writes = input.inputs[4].GetValue<string>();
	bind_data->require_auth = input.inputs[5].GetValue<string>();
	bind_data->group_name = input.inputs[6].GetValue<string>();
	bind_data->drop = input.inputs[7].GetValue<bool>();
	BindStatusColumn(return_types, names);
	return std::move(bind_data);
}

void ApplyApiExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<ApplyApiBindData>();
	if (bind_data.finished) {
		return;
	}
	auto &state = QuackapiState::Get(*context.db);
	if (bind_data.drop) {
		auto dropped = state.DropTableApi(bind_data.table);
		if (dropped == 0) {
			throw InvalidInputException("Table \"%s\" has no API", bind_data.table);
		}
		EmitOneShotStatus(output, bind_data.finished,
		                  StringUtil::Format("Dropped API for %s: %d routes", bind_data.table, dropped));
		return;
	}

	auto base = bind_data.base_path.empty() ? ("/" + bind_data.table) : bind_data.base_path;
	// Normalize: no trailing slash (except the root itself).
	while (base.size() > 1 && base.back() == '/') {
		base.pop_back();
	}
	vector<QuackapiTableOperation> writes;
	for (auto &write : WRITE_OPERATIONS) {
		if (StringUtil::Contains("," + bind_data.writes + ",", "," + string(write.name) + ",")) {
			writes.push_back(write.operation);
		}
	}
	QuackapiAuth auth;
	if (!bind_data.require_auth.empty() && !state.GetAuth(bind_data.require_auth, auth)) {
		throw InvalidInputException("Auth \"%s\" does not exist", bind_data.require_auth);
	}

	Connection con(*context.db);
	auto routes = QuackapiMakeTableRoutes(con, bind_data.table, base == "/" ? string() : base, bind_data.key, writes);
	string message;
	for (auto &route : routes) {
		if (route.pattern.empty()) {
			route.pattern = "/";
		}
		route.require_auth = bind_data.require_auth;
		route.group_name = bind_data.group_name;
		if (!route.group_name.empty()) {
			QuackapiJoinGroup(state, route);
		}
		message += (message.empty() ? "" : ", ") + route.method + " " + route.pattern;
	}
	state.AddTableApi(bind_data.table, routes, bind_data.or_replace);
	EmitOneShotStatus(output, bind_data.finished, "API for " + bind_data.table + ": " + message);
}

TableFunction MakeApplyApiFunction() {
	return MakeApplyDdlFunction("quackapi_apply_table_api",
	                            {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::BOOLEAN},
	                            ApplyApiExec, ApplyApiBind);
}

ParserExtensionPlanResult TableApiPlan(ParserExtensionInfo *, ClientContext &,
                                       unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = static_cast<TableApiParseData &>(*parse_data);
	ParserExtensionPlanResult result;
	result.function = MakeApplyApiFunction();
	result.parameters.push_back(Value::BOOLEAN(data.or_replace));
	result.parameters.push_back(Value(data.table));
	result.parameters.push_back(Value(data.base_path));
	result.parameters.push_back(Value(data.key));
	result.parameters.push_back(Value(data.writes));
	result.parameters.push_back(Value(data.require_auth));
	result.parameters.push_back(Value(data.group_name));
	result.parameters.push_back(Value::BOOLEAN(data.drop));
	FinishDdlPlan(result);
	return result;
}

} // namespace

TableApiDdlParserExtension::TableApiDdlParserExtension() {
	parse_function = QuackapiTokenParse<TableApiParse>;
	plan_function = TableApiPlan;
}

} // namespace duckdb
