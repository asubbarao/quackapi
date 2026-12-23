#include "quackapi_policy.hpp"

#include <algorithm>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/trigger_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/list.hpp"
#include "duckdb/planner/binder.hpp"

#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

bool IsIdentStart(char c) {
	return StringUtil::CharacterIsAlpha(c) || c == '_';
}

bool IsIdentChar(char c) {
	return StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) || c == '_';
}

//! First whitespace-delimited token (space/tab/newline all count as boundaries).
string NextToken(const string &s, idx_t &consumed) {
	idx_t i = 0;
	while (i < s.size() && !StringUtil::CharacterIsSpace(s[i])) {
		i++;
	}
	consumed = i;
	return s.substr(0, i);
}

//! Extract a parenthesized span starting at rest[0] == '('. Balanced parens;
//! ignores parens inside single-quoted strings ('' escape).
bool ExtractParenGroup(const string &rest, idx_t start, string &inner, idx_t &end_out) {
	if (start >= rest.size() || rest[start] != '(') {
		return false;
	}
	int depth = 0;
	bool in_str = false;
	for (idx_t i = start; i < rest.size(); i++) {
		char c = rest[i];
		if (in_str) {
			if (c == '\'') {
				if (i + 1 < rest.size() && rest[i + 1] == '\'') {
					i++; // escaped quote
				} else {
					in_str = false;
				}
			}
			continue;
		}
		if (c == '\'') {
			in_str = true;
			continue;
		}
		if (c == '(') {
			depth++;
		} else if (c == ')') {
			depth--;
			if (depth == 0) {
				inner = rest.substr(start + 1, i - start - 1);
				end_out = i + 1;
				return true;
			}
		}
	}
	return false;
}

//! Parse "col [TYPE], col [TYPE], ..." into names + optional types.
bool ParseColList(const string &inner, vector<string> &names, vector<string> &types, string &err) {
	names.clear();
	types.clear();
	string s = QuackapiTrim(inner);
	if (s.empty()) {
		err = "column list must not be empty";
		return false;
	}
	idx_t i = 0;
	while (i < s.size()) {
		while (i < s.size() && (StringUtil::CharacterIsSpace(s[i]) || s[i] == ',')) {
			i++;
		}
		if (i >= s.size()) {
			break;
		}
		if (!IsIdentStart(s[i])) {
			err = "expected column name in list";
			return false;
		}
		idx_t start = i;
		i++;
		while (i < s.size() && IsIdentChar(s[i])) {
			i++;
		}
		string col = s.substr(start, i - start);
		while (i < s.size() && StringUtil::CharacterIsSpace(s[i])) {
			i++;
		}
		string typ;
		if (i < s.size() && IsIdentStart(s[i])) {
			idx_t ts = i;
			i++;
			while (i < s.size() && IsIdentChar(s[i])) {
				i++;
			}
			typ = StringUtil::Upper(s.substr(ts, i - ts));
			if (typ == "INT") {
				typ = "INTEGER";
			} else if (typ == "BOOL") {
				typ = "BOOLEAN";
			} else if (typ == "TEXT" || typ == "STRING") {
				typ = "VARCHAR";
			} else if (typ == "REAL") {
				typ = "FLOAT";
			}
		}
		names.push_back(col);
		types.push_back(typ);
	}
	if (names.empty()) {
		err = "column list must not be empty";
		return false;
	}
	return true;
}

string JoinComma(const vector<string> &parts) {
	string out;
	for (idx_t i = 0; i < parts.size(); i++) {
		if (i > 0) {
			out += ", ";
		}
		out += parts[i];
	}
	return out;
}

//! Replace whole-word identifier `val` with `replacement` (masking policy body).
string SubstituteValPlaceholder(const string &expr, const string &replacement) {
	string out;
	out.reserve(expr.size() + 8);
	bool in_str = false;
	for (idx_t i = 0; i < expr.size();) {
		char c = expr[i];
		if (in_str) {
			out += c;
			if (c == '\'') {
				if (i + 1 < expr.size() && expr[i + 1] == '\'') {
					out += expr[i + 1];
					i += 2;
					continue;
				}
				in_str = false;
			}
			i++;
			continue;
		}
		if (c == '\'') {
			in_str = true;
			out += c;
			i++;
			continue;
		}
		if (IsIdentStart(c)) {
			idx_t j = i + 1;
			while (j < expr.size() && IsIdentChar(expr[j])) {
				j++;
			}
			string tok = expr.substr(i, j - i);
			if (StringUtil::Lower(tok) == "val") {
				out += replacement;
			} else {
				out += tok;
			}
			i = j;
			continue;
		}
		out += c;
		i++;
	}
	return out;
}

// `physical_relation` is built from parsed catalog/schema/table identifiers. It
// is deliberately not reconstructed from route text, so an attached catalog or
// quoted identifier cannot silently target a different object.
string BuildSecureSubqueryQuoted(const string &physical_relation, const string &where_expr_or_empty,
                                 const vector<std::pair<string, string>> &masked_cols) {
	string where_sql;
	if (!where_expr_or_empty.empty()) {
		where_sql = " WHERE (" + where_expr_or_empty + ")";
	}
	if (masked_cols.empty()) {
		return "SELECT * FROM " + physical_relation + where_sql;
	}
	string excludes;
	string extras;
	for (idx_t i = 0; i < masked_cols.size(); i++) {
		if (i > 0) {
			excludes += ", ";
			extras += ", ";
		}
		// Quote masked column names in EXCLUDE / AS
		string col_esc;
		for (char c : masked_cols[i].first) {
			if (c == '"') {
				col_esc += "\"\"";
			} else {
				col_esc += c;
			}
		}
		string colq = "\"" + col_esc + "\"";
		excludes += colq;
		extras += "(" + masked_cols[i].second + ") AS " + colq;
	}
	return "SELECT * EXCLUDE (" + excludes + "), " + extras + " FROM " + physical_relation + where_sql;
}

//===--------------------------------------------------------------------===//
// DDL parse data
//===--------------------------------------------------------------------===//

struct PolicyDdlParseData : public ParserExtensionParseData {
	//! CREATE_ROW | CREATE_MASK | DROP_ROW | DROP_MASK | BIND_ROW | UNBIND_ROW | BIND_MASK | UNBIND_MASK
	string action;
	bool or_replace = false;
	string name;
	string value_type;          // masking ON <type>
	vector<string> arg_columns; // RAP signature / bind ON cols / mask column
	vector<string> arg_types;
	string expression;
	string table_name;
	string column_name; // masking bind

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto copy = make_uniq<PolicyDdlParseData>();
		copy->action = action;
		copy->or_replace = or_replace;
		copy->name = name;
		copy->value_type = value_type;
		copy->arg_columns = arg_columns;
		copy->arg_types = arg_types;
		copy->expression = expression;
		copy->table_name = table_name;
		copy->column_name = column_name;
		return std::move(copy);
	}
	string ToString() const override {
		return action + " POLICY " + name;
	}
};

ParserExtensionParseResult PolicyDdlParse(ParserExtensionInfo *, const string &query) {
	auto q = QuackapiTrim(query);
	auto upper = StringUtil::Upper(q);

	// ---- DROP ROW ACCESS POLICY / DROP MASKING POLICY ----
	if (StringUtil::StartsWith(upper, "DROP ROW ACCESS POLICY ")) {
		auto name = QuackapiTrim(q.substr(23));
		if (name.empty() || name.find(' ') != string::npos) {
			return ParserExtensionParseResult("DROP ROW ACCESS POLICY expects a single policy name");
		}
		auto data = make_uniq<PolicyDdlParseData>();
		data->action = "DROP_ROW";
		data->name = name;
		return ParserExtensionParseResult(std::move(data));
	}
	if (StringUtil::StartsWith(upper, "DROP MASKING POLICY ")) {
		auto name = QuackapiTrim(q.substr(20));
		if (name.empty() || name.find(' ') != string::npos) {
			return ParserExtensionParseResult("DROP MASKING POLICY expects a single policy name");
		}
		auto data = make_uniq<PolicyDdlParseData>();
		data->action = "DROP_MASK";
		data->name = name;
		return ParserExtensionParseResult(std::move(data));
	}

	// ---- CREATE [OR REPLACE] ROW ACCESS POLICY ----
	bool or_replace = false;
	idx_t pos = 0;
	bool is_create_row = false;
	bool is_create_mask = false;
	if (StringUtil::StartsWith(upper, "CREATE OR REPLACE ROW ACCESS POLICY ")) {
		pos = 36;
		or_replace = true;
		is_create_row = true;
	} else if (StringUtil::StartsWith(upper, "CREATE ROW ACCESS POLICY ")) {
		pos = 25;
		is_create_row = true;
	} else if (StringUtil::StartsWith(upper, "CREATE OR REPLACE MASKING POLICY ")) {
		pos = 33;
		or_replace = true;
		is_create_mask = true;
	} else if (StringUtil::StartsWith(upper, "CREATE MASKING POLICY ")) {
		pos = 22;
		is_create_mask = true;
	}

	if (is_create_row) {
		auto rest = QuackapiTrim(q.substr(pos));
		idx_t name_len = 0;
		auto name = NextToken(rest, name_len);
		if (name.empty() || name_len >= rest.size()) {
			return ParserExtensionParseResult(
			    "CREATE ROW ACCESS POLICY <name> AS (<cols>) RETURNS BOOLEAN USING (<expr>)");
		}
		rest = QuackapiTrim(rest.substr(name_len));
		auto ru = StringUtil::Upper(rest);
		if (!StringUtil::StartsWith(ru, "AS")) {
			return ParserExtensionParseResult("Expected AS (<cols>) after policy name");
		}
		rest = QuackapiTrim(rest.substr(2));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("Expected AS (<cols>)");
		}
		string col_inner;
		idx_t after_cols = 0;
		if (!ExtractParenGroup(rest, 0, col_inner, after_cols)) {
			return ParserExtensionParseResult("Unterminated column list in AS (...)");
		}
		vector<string> cols, types;
		string err;
		if (!ParseColList(col_inner, cols, types, err)) {
			return ParserExtensionParseResult("ROW ACCESS POLICY AS (...): " + err);
		}
		rest = QuackapiTrim(rest.substr(after_cols));
		ru = StringUtil::Upper(rest);
		// RETURNS BOOLEAN
		if (!StringUtil::StartsWith(ru, "RETURNS")) {
			return ParserExtensionParseResult("Expected RETURNS BOOLEAN after AS (...)");
		}
		rest = QuackapiTrim(rest.substr(7));
		ru = StringUtil::Upper(rest);
		if (!StringUtil::StartsWith(ru, "BOOLEAN")) {
			return ParserExtensionParseResult("ROW ACCESS POLICY must RETURNS BOOLEAN");
		}
		rest = QuackapiTrim(rest.substr(7));
		ru = StringUtil::Upper(rest);
		if (!StringUtil::StartsWith(ru, "USING")) {
			return ParserExtensionParseResult("Expected USING (<expr>) after RETURNS BOOLEAN");
		}
		rest = QuackapiTrim(rest.substr(5));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("Expected USING (<expr>)");
		}
		string expr;
		idx_t after_expr = 0;
		if (!ExtractParenGroup(rest, 0, expr, after_expr)) {
			return ParserExtensionParseResult("Unterminated USING (...) expression");
		}
		expr = QuackapiTrim(expr);
		if (expr.empty()) {
			return ParserExtensionParseResult("USING expression must not be empty");
		}
		rest = QuackapiTrim(rest.substr(after_expr));
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after USING (...)");
		}
		auto data = make_uniq<PolicyDdlParseData>();
		data->action = "CREATE_ROW";
		data->or_replace = or_replace;
		data->name = name;
		data->arg_columns = std::move(cols);
		data->arg_types = std::move(types);
		data->expression = expr;
		return ParserExtensionParseResult(std::move(data));
	}

	if (is_create_mask) {
		auto rest = QuackapiTrim(q.substr(pos));
		idx_t name_len = 0;
		auto name = NextToken(rest, name_len);
		if (name.empty() || name_len >= rest.size()) {
			return ParserExtensionParseResult("CREATE MASKING POLICY <name> ON <type> USING (<expr>)");
		}
		rest = QuackapiTrim(rest.substr(name_len));
		auto ru = StringUtil::Upper(rest);
		if (!StringUtil::StartsWith(ru, "ON")) {
			return ParserExtensionParseResult("Expected ON <type> after masking policy name");
		}
		// ON may be followed by space or newline
		if (rest.size() == 2 || !StringUtil::CharacterIsSpace(rest[2])) {
			// "ON" alone without trailing space after token — still need type next
			if (rest.size() == 2) {
				return ParserExtensionParseResult("Expected ON <type> USING (<expr>)");
			}
		}
		rest = QuackapiTrim(rest.substr(2));
		idx_t type_len = 0;
		auto vtype = StringUtil::Upper(NextToken(rest, type_len));
		if (vtype.empty() || type_len >= rest.size()) {
			return ParserExtensionParseResult("Expected ON <type> USING (<expr>)");
		}
		if (vtype == "INT") {
			vtype = "INTEGER";
		} else if (vtype == "BOOL") {
			vtype = "BOOLEAN";
		} else if (vtype == "TEXT" || vtype == "STRING") {
			vtype = "VARCHAR";
		} else if (vtype == "REAL") {
			vtype = "FLOAT";
		}
		rest = QuackapiTrim(rest.substr(type_len));
		ru = StringUtil::Upper(rest);
		if (!StringUtil::StartsWith(ru, "USING")) {
			return ParserExtensionParseResult("Expected USING (<expr>) after ON <type>");
		}
		rest = QuackapiTrim(rest.substr(5));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("Expected USING (<expr>)");
		}
		string expr;
		idx_t after_expr = 0;
		if (!ExtractParenGroup(rest, 0, expr, after_expr)) {
			return ParserExtensionParseResult("Unterminated USING (...) expression");
		}
		expr = QuackapiTrim(expr);
		if (expr.empty()) {
			return ParserExtensionParseResult("USING expression must not be empty");
		}
		rest = QuackapiTrim(rest.substr(after_expr));
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after USING (...)");
		}
		auto data = make_uniq<PolicyDdlParseData>();
		data->action = "CREATE_MASK";
		data->or_replace = or_replace;
		data->name = name;
		data->value_type = vtype;
		data->expression = expr;
		return ParserExtensionParseResult(std::move(data));
	}

	// ---- ALTER TABLE … ----
	if (StringUtil::StartsWith(upper, "ALTER TABLE ")) {
		auto rest = QuackapiTrim(q.substr(12));
		auto tokens = Parser::Tokenize(rest);
		if (tokens.empty()) {
			return ParserExtensionParseResult();
		}
		idx_t name_tokens = 1;
		while (name_tokens + 1 < tokens.size() && rest[tokens[name_tokens].start] == '.') {
			name_tokens += 2;
		}
		auto name_end = name_tokens < tokens.size() ? tokens[name_tokens].start : rest.size();
		QualifiedName name;
		string name_error;
		if (!QualifiedName::TryParse(QuackapiTrim(rest.substr(0, name_end)), name, name_error)) {
			return ParserExtensionParseResult();
		}
		auto table = name.ToString();
		rest = QuackapiTrim(rest.substr(name_end));
		auto ru = StringUtil::Upper(rest);

		// ADD [OR REPLACE] ROW ACCESS POLICY <p> ON (<cols>)
		bool add_or_replace = false;
		if (StringUtil::StartsWith(ru, "ADD OR REPLACE ROW ACCESS POLICY ")) {
			rest = QuackapiTrim(rest.substr(33));
			add_or_replace = true;
		} else if (StringUtil::StartsWith(ru, "ADD ROW ACCESS POLICY ")) {
			rest = QuackapiTrim(rest.substr(22));
		} else if (StringUtil::StartsWith(ru, "DROP ROW ACCESS POLICY ")) {
			auto pname = QuackapiTrim(rest.substr(23));
			if (pname.empty() || pname.find(' ') != string::npos) {
				return ParserExtensionParseResult("ALTER TABLE … DROP ROW ACCESS POLICY expects a policy name");
			}
			auto data = make_uniq<PolicyDdlParseData>();
			data->action = "UNBIND_ROW";
			data->table_name = table;
			data->name = pname;
			return ParserExtensionParseResult(std::move(data));
		} else if (StringUtil::StartsWith(ru, "MODIFY COLUMN ") || StringUtil::StartsWith(ru, "ALTER COLUMN ")) {
			idx_t skip = StringUtil::StartsWith(ru, "MODIFY COLUMN ") ? 14 : 13;
			rest = QuackapiTrim(rest.substr(skip));
			// column name
			string col;
			idx_t ci = 0;
			if (rest.empty()) {
				return ParserExtensionParseResult("ALTER TABLE … COLUMN expects a column name");
			}
			if (rest[0] == '"') {
				return ParserExtensionParseResult("Quoted column names in SET MASKING POLICY not yet supported");
			}
			while (ci < rest.size() && IsIdentChar(rest[ci])) {
				ci++;
			}
			col = rest.substr(0, ci);
			rest = QuackapiTrim(rest.substr(ci));
			ru = StringUtil::Upper(rest);
			if (StringUtil::StartsWith(ru, "SET MASKING POLICY ")) {
				auto pname = QuackapiTrim(rest.substr(19));
				if (pname.empty() || pname.find(' ') != string::npos) {
					return ParserExtensionParseResult("SET MASKING POLICY expects a policy name");
				}
				auto data = make_uniq<PolicyDdlParseData>();
				data->action = "BIND_MASK";
				data->or_replace = true; // SET replaces
				data->table_name = table;
				data->column_name = col;
				data->name = pname;
				return ParserExtensionParseResult(std::move(data));
			}
			if (StringUtil::StartsWith(ru, "UNSET MASKING POLICY") ||
			    StringUtil::StartsWith(ru, "DROP MASKING POLICY")) {
				auto data = make_uniq<PolicyDdlParseData>();
				data->action = "UNBIND_MASK";
				data->table_name = table;
				data->column_name = col;
				return ParserExtensionParseResult(std::move(data));
			}
			// Not our ALTER COLUMN form — leave to core.
			return ParserExtensionParseResult();
		} else {
			// Not a policy ALTER — leave to DuckDB core.
			return ParserExtensionParseResult();
		}

		// ADD ROW ACCESS POLICY path continues
		idx_t pname_len = 0;
		string pname = NextToken(rest, pname_len);
		if (pname.empty()) {
			return ParserExtensionParseResult("ADD ROW ACCESS POLICY expects a policy name");
		}
		rest = pname_len >= rest.size() ? string() : QuackapiTrim(rest.substr(pname_len));
		ru = StringUtil::Upper(rest);
		if (!StringUtil::StartsWith(ru, "ON")) {
			return ParserExtensionParseResult("Expected ON (<cols>) after policy name");
		}
		rest = QuackapiTrim(rest.substr(2));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("Expected ON (<cols>)");
		}
		string col_inner;
		idx_t after = 0;
		if (!ExtractParenGroup(rest, 0, col_inner, after)) {
			return ParserExtensionParseResult("Unterminated ON (...) column list");
		}
		vector<string> cols, types;
		string err;
		if (!ParseColList(col_inner, cols, types, err)) {
			return ParserExtensionParseResult("ON (...): " + err);
		}
		rest = QuackapiTrim(rest.substr(after));
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after ON (...)");
		}
		auto data = make_uniq<PolicyDdlParseData>();
		data->action = "BIND_ROW";
		data->or_replace = add_or_replace;
		data->table_name = table;
		data->name = pname;
		data->arg_columns = std::move(cols);
		return ParserExtensionParseResult(std::move(data));
	}

	return ParserExtensionParseResult();
}

//===--------------------------------------------------------------------===//
// Apply table function
//===--------------------------------------------------------------------===//

struct ApplyPolicyBindData : public TableFunctionData {
	string action;
	bool or_replace = false;
	string name;
	string value_type;
	vector<string> arg_columns;
	vector<string> arg_types;
	string expression;
	string table_name;
	string column_name;
	bool finished = false;
};

unique_ptr<FunctionData> ApplyPolicyBind(ClientContext &, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<ApplyPolicyBindData>();
	bind_data->action = input.inputs[0].GetValue<string>();
	bind_data->or_replace = input.inputs[1].GetValue<bool>();
	bind_data->name = input.inputs[2].GetValue<string>();
	bind_data->value_type = input.inputs[3].GetValue<string>();
	auto strings = [](const Value &value) {
		vector<string> result;
		for (const auto &entry : ListValue::GetChildren(value)) {
			result.push_back(entry.GetValue<string>());
		}
		return result;
	};
	bind_data->arg_columns = strings(input.inputs[4]);
	bind_data->arg_types = strings(input.inputs[5]);
	bind_data->expression = input.inputs[6].GetValue<string>();
	bind_data->table_name = input.inputs[7].GetValue<string>();
	bind_data->column_name = input.inputs[8].GetValue<string>();
	BindStatusColumn(return_types, names);
	return std::move(bind_data);
}

//! The catalog entry a name refers to, found the way DuckDB's binder finds it. "a.b" can be database.table or
//! schema.table, so splitting the name here instead would miss one of them. Null when nothing has that name.
optional_ptr<CatalogEntry> LookupAsBinder(ClientContext &context, CatalogType type, const QualifiedName &name) {
	CatalogEntryRetriever retriever(context);
	return retriever.GetEntry(EntryLookupInfo(type, Binder::BindTableName(retriever, name)),
	                          OnEntryNotFound::RETURN_NULL);
}

//! One spelling per table for a policy binding, so that two names for a table cannot carry two policies and a name
//! that depends on USE keeps meaning the same table. Handlers run on fresh connections, so a table those find by its
//! bare name keeps the bare name. A table that does not exist keeps the name as written.
string PolicyTableName(ClientContext &context, const string &table_name) {
	QualifiedName name;
	string error;
	if (!QualifiedName::TryParse(table_name, name, error)) {
		return table_name;
	}
	auto entry = LookupAsBinder(context, CatalogType::TABLE_ENTRY, name);
	if (!entry) {
		return table_name;
	}
	auto &schema = entry->ParentSchema();
	auto full_name = schema.GetQualifiedName(entry->name);
	Connection fresh(*context.db);
	const bool in_default = full_name.Path().size() == 3 && schema.name == "main" &&
	                        full_name.Catalog() == DatabaseManager::GetDefaultDatabase(*fresh.context);
	return in_default ? QualifiedName(entry->name).ToString() : full_name.ToString();
}

void ApplyPolicyExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<ApplyPolicyBindData>();
	if (bind_data.finished) {
		return;
	}
	auto &state = QuackapiState::Get(*context.db);
	string message;
	const auto &cols = bind_data.arg_columns;
	const auto &types = bind_data.arg_types;
	if (!bind_data.table_name.empty()) {
		bind_data.table_name = PolicyTableName(context, bind_data.table_name);
	}

	if (bind_data.action == "CREATE_ROW") {
		QuackapiRowAccessPolicy p;
		p.name = bind_data.name;
		p.arg_columns = cols;
		p.arg_types = types;
		while (p.arg_types.size() < p.arg_columns.size()) {
			p.arg_types.push_back("");
		}
		p.expression = bind_data.expression;
		state.AddRowAccessPolicy(p, bind_data.or_replace);
		message = StringUtil::Format("Row access policy %s", p.name);
	} else if (bind_data.action == "CREATE_MASK") {
		QuackapiMaskingPolicy p;
		p.name = bind_data.name;
		p.value_type = bind_data.value_type;
		p.expression = bind_data.expression;
		state.AddMaskingPolicy(p, bind_data.or_replace);
		message = StringUtil::Format("Masking policy %s ON %s", p.name, p.value_type);
	} else if (bind_data.action == "DROP_ROW") {
		if (!state.DropRowAccessPolicy(bind_data.name)) {
			throw InvalidInputException("Row access policy \"%s\" does not exist", bind_data.name);
		}
		message = StringUtil::Format("Dropped row access policy %s", bind_data.name);
	} else if (bind_data.action == "DROP_MASK") {
		if (!state.DropMaskingPolicy(bind_data.name)) {
			throw InvalidInputException("Masking policy \"%s\" does not exist", bind_data.name);
		}
		message = StringUtil::Format("Dropped masking policy %s", bind_data.name);
	} else if (bind_data.action == "BIND_ROW") {
		QuackapiRowAccessBinding b;
		b.table_name = bind_data.table_name;
		b.policy_name = bind_data.name;
		b.columns = cols;
		state.BindRowAccessPolicy(b, bind_data.or_replace);
		message = StringUtil::Format("Bound row access policy %s on %s", b.policy_name, b.table_name);
	} else if (bind_data.action == "UNBIND_ROW") {
		if (!state.UnbindRowAccessPolicy(bind_data.table_name, bind_data.name)) {
			throw InvalidInputException("Table \"%s\" has no row access policy \"%s\"", bind_data.table_name,
			                            bind_data.name);
		}
		message = StringUtil::Format("Dropped row access policy %s from %s", bind_data.name, bind_data.table_name);
	} else if (bind_data.action == "BIND_MASK") {
		QuackapiMaskingBinding b;
		b.table_name = bind_data.table_name;
		b.column_name = bind_data.column_name;
		b.policy_name = bind_data.name;
		state.BindMaskingPolicy(b, bind_data.or_replace);
		message = StringUtil::Format("Set masking policy %s on %s.%s", b.policy_name, b.table_name, b.column_name);
	} else if (bind_data.action == "UNBIND_MASK") {
		if (!state.UnbindMaskingPolicy(bind_data.table_name, bind_data.column_name)) {
			throw InvalidInputException("Column \"%s\".\"%s\" has no masking policy", bind_data.table_name,
			                            bind_data.column_name);
		}
		message = StringUtil::Format("Unset masking policy on %s.%s", bind_data.table_name, bind_data.column_name);
	} else {
		throw InvalidInputException("Unknown policy action \"%s\"", bind_data.action);
	}

	EmitOneShotStatus(output, bind_data.finished, message);
}

TableFunction MakeApplyPolicyFunction() {
	// action, or_replace, name, value_type, arg_columns, arg_types, expression, table, column
	return MakeApplyDdlFunction("quackapi_apply_policy",
	                            {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	                             LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                            ApplyPolicyExec, ApplyPolicyBind);
}

ParserExtensionPlanResult PolicyDdlPlan(ParserExtensionInfo *, ClientContext &,
                                        unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = static_cast<PolicyDdlParseData &>(*parse_data);
	ParserExtensionPlanResult result;
	result.function = MakeApplyPolicyFunction();
	result.parameters.push_back(Value(data.action));
	result.parameters.push_back(Value::BOOLEAN(data.or_replace));
	result.parameters.push_back(Value(data.name));
	result.parameters.push_back(Value(data.value_type));
	auto strings = [](const vector<string> &entries) {
		vector<Value> values;
		for (const auto &entry : entries) {
			values.emplace_back(entry);
		}
		return Value::LIST(LogicalType::VARCHAR, std::move(values));
	};
	result.parameters.push_back(strings(data.arg_columns));
	result.parameters.push_back(strings(data.arg_types));
	result.parameters.push_back(Value(data.expression));
	result.parameters.push_back(Value(data.table_name));
	result.parameters.push_back(Value(data.column_name));
	FinishDdlPlan(result);
	return result;
}

//===--------------------------------------------------------------------===//
// quackapi_policies()
//===--------------------------------------------------------------------===//

struct PolicyRow {
	string name;
	string kind;
	string signature;
	string expression;
	string bound_table;
	string bound_columns;
};

struct PoliciesBindData : public TableFunctionData {};

struct PoliciesGlobalState : public GlobalTableFunctionState {
	vector<PolicyRow> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> PoliciesBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                      vector<Identifier> &names) {
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("kind");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("signature");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("expression");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("bound_table");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("bound_columns");
	return make_uniq<PoliciesBindData>();
}

unique_ptr<GlobalTableFunctionState> PoliciesInit(ClientContext &context, TableFunctionInitInput &) {
	auto st = make_uniq<PoliciesGlobalState>();
	auto &state = QuackapiState::Get(*context.db);
	auto raps = state.SnapshotRowAccessPolicies();
	auto masks = state.SnapshotMaskingPolicies();
	auto rap_binds = state.SnapshotRowAccessBindings();
	auto mask_binds = state.SnapshotMaskingBindings();

	for (auto &p : raps) {
		string sig = "(";
		for (idx_t i = 0; i < p.arg_columns.size(); i++) {
			if (i > 0) {
				sig += ", ";
			}
			sig += p.arg_columns[i];
			if (i < p.arg_types.size() && !p.arg_types[i].empty()) {
				sig += " ";
				sig += p.arg_types[i];
			}
		}
		sig += ") RETURNS BOOLEAN";
		bool any = false;
		for (auto &b : rap_binds) {
			if (b.policy_name == p.name) {
				PolicyRow row;
				row.name = p.name;
				row.kind = "ROW_ACCESS";
				row.signature = sig;
				row.expression = p.expression;
				row.bound_table = b.table_name;
				row.bound_columns = JoinComma(b.columns);
				st->rows.push_back(std::move(row));
				any = true;
			}
		}
		if (!any) {
			PolicyRow row;
			row.name = p.name;
			row.kind = "ROW_ACCESS";
			row.signature = sig;
			row.expression = p.expression;
			st->rows.push_back(std::move(row));
		}
	}
	for (auto &p : masks) {
		string sig = "ON " + p.value_type;
		bool any = false;
		for (auto &b : mask_binds) {
			if (b.policy_name == p.name) {
				PolicyRow row;
				row.name = p.name;
				row.kind = "MASKING";
				row.signature = sig;
				row.expression = p.expression;
				row.bound_table = b.table_name;
				row.bound_columns = b.column_name;
				st->rows.push_back(std::move(row));
				any = true;
			}
		}
		if (!any) {
			PolicyRow row;
			row.name = p.name;
			row.kind = "MASKING";
			row.signature = sig;
			row.expression = p.expression;
			st->rows.push_back(std::move(row));
		}
	}
	return std::move(st);
}

void PoliciesExec(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<PoliciesGlobalState>();
	idx_t row = 0;
	while (state.offset < state.rows.size() && row < STANDARD_VECTOR_SIZE) {
		auto &r = state.rows[state.offset];
		output.SetValue(0, row, Value(r.name));
		output.SetValue(1, row, Value(r.kind));
		output.SetValue(2, row, Value(r.signature));
		output.SetValue(3, row, Value(r.expression));
		output.SetValue(4, row, Value(r.bound_table));
		output.SetValue(5, row, Value(r.bound_columns));
		row++;
		state.offset++;
	}
	output.SetChildCardinality(row);
}

} // namespace

//===--------------------------------------------------------------------===//
// Enforcement rewrite
//===--------------------------------------------------------------------===//

//! Full name of a catalog relation: database, schema path, name. It comes from the catalog entry, never from how a
//! handler or a policy spelled the name.
using PolicyTableIdentity = QualifiedName;

string QuoteCatalogIdentifier(const string &ident) {
	string out = "\"";
	for (auto c : ident) {
		if (c == '"') {
			out += "\"\"";
		} else {
			out += c;
		}
	}
	return out + "\"";
}

bool SameCatalogIdentifier(const string &left, const string &right) {
	return StringUtil::Lower(left) == StringUtil::Lower(right);
}

string QuotePolicyTableIdentity(const PolicyTableIdentity &identity) {
	string result;
	for (auto &part : identity.Path()) {
		result += (result.empty() ? "" : ".") + QuoteCatalogIdentifier(part.GetIdentifierName());
	}
	return result;
}

//! Replace a policy signature argument without touching SQL string literals.
string ReplacePolicyIdentifiers(const string &expr, const vector<string> &from, const vector<string> &to) {
	string out;
	bool in_str = false;
	for (idx_t i = 0; i < expr.size();) {
		if (in_str) {
			out += expr[i];
			if (expr[i] == '\'') {
				if (i + 1 < expr.size() && expr[i + 1] == '\'') {
					out += expr[i + 1];
					i += 2;
					continue;
				}
				in_str = false;
			}
			i++;
			continue;
		}
		if (expr[i] == '\'') {
			in_str = true;
			out += expr[i++];
			continue;
		}
		if (expr[i] == '"') {
			idx_t begin = i++;
			string token;
			while (i < expr.size()) {
				if (expr[i] == '"') {
					if (i + 1 < expr.size() && expr[i + 1] == '"') {
						token += '"';
						i += 2;
						continue;
					}
					i++;
					break;
				}
				token += expr[i++];
			}
			bool replaced = false;
			for (idx_t j = 0; j < from.size() && j < to.size(); j++) {
				if (SameCatalogIdentifier(token, from[j])) {
					out += QuoteCatalogIdentifier(to[j]);
					replaced = true;
					break;
				}
			}
			if (!replaced) {
				out += expr.substr(begin, i - begin);
			}
			continue;
		}
		if (IsIdentStart(expr[i])) {
			idx_t end = i + 1;
			while (end < expr.size() && IsIdentChar(expr[end])) {
				end++;
			}
			auto token = expr.substr(i, end - i);
			bool replaced = false;
			for (idx_t j = 0; j < from.size() && j < to.size(); j++) {
				if (SameCatalogIdentifier(token, from[j])) {
					out += QuoteCatalogIdentifier(to[j]);
					replaced = true;
					break;
				}
			}
			if (!replaced) {
				out += token;
			}
			i = end;
			continue;
		}
		out += expr[i++];
	}
	return out;
}

struct PolicyRewriteContext {
	DatabaseInstance &db;
	Connection con;
	const vector<QuackapiRowAccessBinding> &rap_bindings;
	const vector<QuackapiMaskingBinding> &mask_bindings;
	bool authenticated;
	bool deny_unauthenticated = false;
	//! A protected table was replaced, so the handler's own text must not run
	bool rewritten = false;
	string error;
	unordered_map<string, bool> macro_cache;
	vector<string> cte_names;
	//! Tables whose triggers are being inspected
	vector<PolicyTableIdentity> trigger_tables;
	unordered_map<string, PolicyTableIdentity> binding_identities;

	const PolicyTableIdentity *BindingIdentity(const string &table_name) {
		auto found = binding_identities.find(table_name);
		if (found != binding_identities.end()) {
			return &found->second;
		}
		QualifiedName name;
		string parse_error;
		if (!QualifiedName::TryParse(table_name, name, parse_error)) {
			Reject("policy binding has an invalid catalog identity");
			return nullptr;
		}
		auto entry = LookupAsBinder(*con.context, CatalogType::TABLE_ENTRY, name);
		// A binding whose table is gone matches nothing.
		return &binding_identities.emplace(table_name, entry ? IdentityOf(*entry) : PolicyTableIdentity())
		            .first->second;
	}

	static PolicyTableIdentity IdentityOf(CatalogEntry &entry) {
		return entry.ParentSchema().GetQualifiedName(entry.name);
	}

	PolicyRewriteContext(DatabaseInstance &db_p, const vector<QuackapiRowAccessBinding> &rap_bindings_p,
	                     const vector<QuackapiMaskingBinding> &mask_bindings_p, bool authenticated_p)
	    : db(db_p), con(db_p), rap_bindings(rap_bindings_p), mask_bindings(mask_bindings_p),
	      authenticated(authenticated_p) {
	}

	void Reject(const string &reason) {
		if (error.empty()) {
			error = reason;
		}
		if (!authenticated) {
			deny_unauthenticated = true;
		}
	}
};

bool ParseSecureSubquery(const string &sql, unique_ptr<SelectStatement> &out) {
	try {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
			return false;
		}
		out.reset(static_cast<SelectStatement *>(parser.statements[0].release()));
		return true;
	} catch (...) {
		return false;
	}
}

bool RewritePolicyQueryNode(QueryNode &node, PolicyRewriteContext &ctx);
bool RewritePolicySelect(SelectStatement &statement, PolicyRewriteContext &ctx);

//! True when calling `name` runs a macro, whose body is not inspected. DuckDB looks a name like "x.f" up as written
//! first and then reads x.f() as f(x), so the bare name counts too.
bool CallsMacro(const QualifiedName &name, PolicyRewriteContext &ctx) {
	auto key = name.ToString();
	auto cached = ctx.macro_cache.find(key);
	if (cached != ctx.macro_cache.end()) {
		return cached->second;
	}
	auto is_macro = [&](const QualifiedName &candidate) {
		auto entry = LookupAsBinder(*ctx.con.context, CatalogType::SCALAR_FUNCTION_ENTRY, candidate);
		return entry && entry->type == CatalogType::MACRO_ENTRY;
	};
	const bool result = is_macro(name) || (name.Path().size() > 1 && is_macro(QualifiedName(name.Name())));
	ctx.macro_cache.emplace(std::move(key), result);
	return result;
}

//! Policy-bearing relations can occur in scalar/EXISTS/IN subqueries inside a
//! SELECT list, predicate, join condition, or modifier — not only in FROM.
//! Walk parsed expressions recursively so those reads receive the same AST
//! rewrite as top-level relation sources.
bool RewritePolicyExpression(ParsedExpression &expression, PolicyRewriteContext &ctx) {
	if (!ctx.error.empty()) {
		return false;
	}
	try {
		const auto expression_class = expression.GetExpressionClass();
		if ((expression_class == ExpressionClass::FUNCTION &&
		     CallsMacro(expression.Cast<FunctionExpression>().GetQualifiedName(), ctx)) ||
		    (expression_class == ExpressionClass::WINDOW &&
		     CallsMacro(expression.Cast<WindowExpression>().GetQualifiedName(), ctx))) {
			ctx.Reject("policy enforcement rejects scalar macro dependencies");
			return false;
		}
		if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			auto &subquery = expression.Cast<SubqueryExpression>();
			if (!subquery.Subquery() || !RewritePolicySelect(*subquery.SubqueryMutable(), ctx)) {
				if (ctx.error.empty() && !ctx.deny_unauthenticated) {
					ctx.Reject("policy enforcement could not inspect a nested subquery");
				}
				return false;
			}
		}
		bool rewritten = true;
		ParsedExpressionIterator::EnumerateChildren(expression, [&](ParsedExpression &child) {
			if (rewritten && !RewritePolicyExpression(child, ctx)) {
				rewritten = false;
			}
		});
		return rewritten && ctx.error.empty();
	} catch (...) {
		ctx.Reject("policy enforcement could not inspect a nested expression");
		return false;
	}
}

bool RewritePolicyModifiers(QueryNode &node, PolicyRewriteContext &ctx) {
	bool rewritten = true;
	try {
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(node, [&](unique_ptr<ParsedExpression> &expression) {
			if (rewritten && expression && !RewritePolicyExpression(*expression, ctx)) {
				rewritten = false;
			}
		});
	} catch (...) {
		ctx.Reject("policy enforcement could not inspect a query modifier");
		return false;
	}
	return rewritten && ctx.error.empty();
}

bool RewritePolicySelect(SelectStatement &statement, PolicyRewriteContext &ctx) {
	if (!statement.node) {
		ctx.Reject("policy enforcement could not inspect an empty SELECT statement");
		return false;
	}
	return RewritePolicyQueryNode(*statement.node, ctx);
}

//! The policies bound to one table. False when the request has to be refused; `ctx` then says why.
bool FindTablePolicy(PolicyRewriteContext &ctx, const PolicyTableIdentity &identity, QuackapiTablePolicy &policy) {
	const QuackapiRowAccessBinding *rap_binding = nullptr;
	vector<reference<const QuackapiMaskingBinding>> masks;
	for (auto &binding : ctx.rap_bindings) {
		auto bound = ctx.BindingIdentity(binding.table_name);
		if (!bound) {
			return false;
		}
		if (identity == *bound) {
			rap_binding = &binding;
			break;
		}
	}
	for (auto &binding : ctx.mask_bindings) {
		auto bound = ctx.BindingIdentity(binding.table_name);
		if (!bound) {
			return false;
		}
		if (identity == *bound) {
			masks.push_back(binding);
		}
	}
	if (!rap_binding && masks.empty()) {
		return true;
	}
	policy.bound = true;
	if (!ctx.authenticated) {
		ctx.deny_unauthenticated = true;
		return false;
	}
	auto &state = QuackapiState::Get(ctx.db);
	if (rap_binding) {
		QuackapiRowAccessPolicy rap;
		if (!state.GetRowAccessPolicy(rap_binding->policy_name, rap)) {
			ctx.Reject("row-access policy binding references a missing policy");
			return false;
		}
		policy.row_filter = ReplacePolicyIdentifiers(rap.expression, rap.arg_columns, rap_binding->columns);
	}
	for (auto &entry : masks) {
		auto &binding = entry.get();
		QuackapiMaskingPolicy mask;
		if (!state.GetMaskingPolicy(binding.policy_name, mask)) {
			ctx.Reject("masking policy binding references a missing policy");
			return false;
		}
		policy.masks.emplace_back(
		    binding.column_name,
		    SubstituteValPlaceholder(mask.expression, QuoteCatalogIdentifier(binding.column_name)));
	}
	return true;
}

//! Built-in table functions that turn their arguments into rows and read nothing else. Any other table function may
//! run SQL or read a table by name.
bool ReadsOnlyItsArguments(const QualifiedName &name, PolicyRewriteContext &ctx) {
	static const vector<string> functions = {"unnest", "range", "generate_series", "json_each", "json_tree"};
	auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_FUNCTION_ENTRY, name);
	return entry && entry->type == CatalogType::TABLE_FUNCTION_ENTRY && entry->ParentCatalog().IsSystemCatalog() &&
	       std::any_of(functions.begin(), functions.end(),
	                   [&](const string &function) { return entry->name == function; });
}

bool RewritePolicyTableRef(unique_ptr<TableRef> &ref, PolicyRewriteContext &ctx) {
	if (!ref || !ctx.error.empty()) {
		return false;
	}
	switch (ref->type) {
	case TableReferenceType::BASE_TABLE: {
		auto &base = ref->Cast<BaseTableRef>();
		const auto &name = base.GetQualifiedName();
		if (name.Schema().empty() && name.Catalog().empty()) {
			for (auto it = ctx.cte_names.rbegin(); it != ctx.cte_names.rend(); ++it) {
				if (SameCatalogIdentifier(*it, name.Name().GetIdentifierName())) {
					return true;
				}
			}
		}
		auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_ENTRY, name);
		if (!entry) {
			// No table or view: a file scan, or an error when the handler is planned.
			return true;
		}
		if (entry->type != CatalogType::TABLE_ENTRY) {
			// A view can hide a protected relation. Do not infer dependencies from
			// view SQL text: reject the indirect source until it has a bound rewrite.
			ctx.Reject("policy enforcement rejects indirect view reads");
			return false;
		}
		const auto identity = PolicyRewriteContext::IdentityOf(*entry);

		QuackapiTablePolicy policy;
		if (!FindTablePolicy(ctx, identity, policy)) {
			return false;
		}
		if (!policy.bound) {
			return true;
		}
		unique_ptr<SelectStatement> secure_query;
		if (!ParseSecureSubquery(
		        BuildSecureSubqueryQuoted(QuotePolicyTableIdentity(identity), policy.row_filter, policy.masks),
		        secure_query)) {
			ctx.Reject("policy enforcement could not construct a secure subquery");
			return false;
		}
		Identifier alias = ref->alias.empty() ? base.Table() : ref->alias;
		auto replacement = make_uniq<SubqueryRef>(std::move(secure_query), alias);
		ref->CopyProperties(*replacement);
		replacement->alias = alias;
		ref = std::move(replacement);
		ctx.rewritten = true;
		return true;
	}
	case TableReferenceType::SUBQUERY:
		return RewritePolicySelect(*ref->Cast<SubqueryRef>().subquery, ctx);
	case TableReferenceType::JOIN: {
		auto &join = ref->Cast<JoinRef>();
		if (!RewritePolicyTableRef(join.left, ctx) || !RewritePolicyTableRef(join.right, ctx)) {
			return false;
		}
		return !join.condition || RewritePolicyExpression(*join.condition, ctx);
	}
	case TableReferenceType::PIVOT: {
		auto &pivot = ref->Cast<PivotRef>();
		if (!RewritePolicyTableRef(pivot.source, ctx)) {
			return false;
		}
		for (auto &aggregate : pivot.aggregates) {
			if (aggregate && !RewritePolicyExpression(*aggregate, ctx)) {
				return false;
			}
		}
		for (auto &column : pivot.pivots) {
			if (column.subquery) {
				ctx.Reject("policy enforcement rejects a PIVOT over the values of a subquery");
				return false;
			}
			for (auto &expression : column.pivot_expressions) {
				if (expression && !RewritePolicyExpression(*expression, ctx)) {
					return false;
				}
			}
			for (auto &value : column.entries) {
				if (value.expr && !RewritePolicyExpression(*value.expr, ctx)) {
					return false;
				}
			}
		}
		return true;
	}
	case TableReferenceType::TABLE_FUNCTION: {
		auto &table_function = ref->Cast<TableFunctionRef>();
		if (table_function.subquery || !table_function.function ||
		    table_function.function->GetExpressionClass() != ExpressionClass::FUNCTION ||
		    !ReadsOnlyItsArguments(table_function.function->Cast<FunctionExpression>().GetQualifiedName(), ctx)) {
			ctx.Reject("policy enforcement rejects table functions and table macros");
			return false;
		}
		return RewritePolicyExpression(*table_function.function, ctx);
	}
	case TableReferenceType::CTE:
	case TableReferenceType::EMPTY_FROM:
		return true;
	case TableReferenceType::EXPRESSION_LIST: {
		auto &values = ref->Cast<ExpressionListRef>();
		for (auto &row : values.values) {
			for (auto &expression : row) {
				if (expression && !RewritePolicyExpression(*expression, ctx)) {
					return false;
				}
			}
		}
		return true;
	}
	default:
		ctx.Reject("policy enforcement rejects an unsupported relation source");
		return false;
	}
}

bool IsProtected(const PolicyTableIdentity &identity, PolicyRewriteContext &ctx) {
	auto is_bound = [&](const string &table_name) {
		auto bound = ctx.BindingIdentity(table_name);
		return bound && identity == *bound;
	};
	return std::any_of(ctx.rap_bindings.begin(), ctx.rap_bindings.end(),
	                   [&](const QuackapiRowAccessBinding &binding) { return is_bound(binding.table_name); }) ||
	       std::any_of(ctx.mask_bindings.begin(), ctx.mask_bindings.end(),
	                   [&](const QuackapiMaskingBinding &binding) { return is_bound(binding.table_name); });
}

//! A trigger runs with the write that fires it, and its body cannot be rewritten from here, so a body that reaches a
//! protected table refuses the write.
bool CheckTriggers(TableCatalogEntry &table, const vector<TriggerEventType> &events, PolicyRewriteContext &ctx) {
	const auto identity = PolicyRewriteContext::IdentityOf(table);
	if (std::find(ctx.trigger_tables.begin(), ctx.trigger_tables.end(), identity) != ctx.trigger_tables.end()) {
		return true;
	}
	vector<reference<const TriggerCatalogEntry>> triggers;
	table.ScanTriggers(table.ParentCatalog().GetCatalogTransaction(*ctx.con.context), [&](CatalogEntry &entry) {
		auto &trigger = entry.Cast<TriggerCatalogEntry>();
		if (std::find(events.begin(), events.end(), trigger.event_type) != events.end()) {
			triggers.push_back(trigger);
		}
	});
	ctx.trigger_tables.push_back(identity);
	// The common table expressions of the write are not in scope in the body.
	auto outer_ctes = std::move(ctx.cte_names);
	const bool outer_rewritten = ctx.rewritten;
	for (auto &entry : triggers) {
		auto &trigger = entry.get();
		ctx.cte_names.clear();
		for (auto &transition : {trigger.referencing_new_table, trigger.referencing_old_table}) {
			if (!transition.empty()) {
				ctx.cte_names.push_back(transition.GetIdentifierName());
			}
		}
		ctx.rewritten = false;
		auto action = trigger.trigger_action->Copy();
		if (!RewritePolicyQueryNode(*action, ctx) || ctx.rewritten) {
			ctx.Reject("policy enforcement rejects a write that fires a trigger on a protected table");
			break;
		}
	}
	ctx.cte_names = std::move(outer_ctes);
	ctx.rewritten = outer_rewritten;
	ctx.trigger_tables.pop_back();
	return ctx.error.empty() && !ctx.deny_unauthenticated;
}

//! A write goes through only when its target is a table without a policy.
bool CheckWriteTarget(const QualifiedName &name, const vector<TriggerEventType> &events, PolicyRewriteContext &ctx) {
	auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_ENTRY, name);
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		ctx.Reject("policy enforcement could not resolve the table a statement writes to");
		return false;
	}
	if (IsProtected(PolicyRewriteContext::IdentityOf(*entry), ctx)) {
		ctx.Reject("policy enforcement rejects a write to a protected table");
		return false;
	}
	return ctx.error.empty() && CheckTriggers(entry->Cast<TableCatalogEntry>(), events, ctx);
}

bool CheckWriteTarget(const unique_ptr<TableRef> &target, const vector<TriggerEventType> &events,
                      PolicyRewriteContext &ctx) {
	if (!target || target->type != TableReferenceType::BASE_TABLE) {
		ctx.Reject("policy enforcement could not resolve the table a statement writes to");
		return false;
	}
	return CheckWriteTarget(target->Cast<BaseTableRef>().GetQualifiedName(), events, ctx);
}

bool RewritePolicyExpressions(vector<unique_ptr<ParsedExpression>> &expressions, PolicyRewriteContext &ctx) {
	return std::all_of(expressions.begin(), expressions.end(), [&](unique_ptr<ParsedExpression> &expression) {
		return !expression || RewritePolicyExpression(*expression, ctx);
	});
}

bool RewritePolicySet(const unique_ptr<UpdateSetInfo> &set_info, PolicyRewriteContext &ctx) {
	return !set_info || (RewritePolicyExpressions(set_info->expressions, ctx) &&
	                     (!set_info->condition || RewritePolicyExpression(*set_info->condition, ctx)));
}

bool RewritePolicyInsert(InsertQueryNode &insert, PolicyRewriteContext &ctx) {
	vector<TriggerEventType> events = {TriggerEventType::INSERT_EVENT};
	if (insert.on_conflict_info) {
		events.push_back(TriggerEventType::UPDATE_EVENT);
	}
	if (!CheckWriteTarget(insert.qualified_name, events, ctx) ||
	    (insert.select_statement && !RewritePolicySelect(*insert.select_statement, ctx))) {
		return false;
	}
	if (insert.on_conflict_info) {
		auto &conflict = *insert.on_conflict_info;
		if (!RewritePolicySet(conflict.set_info, ctx) ||
		    (conflict.condition && !RewritePolicyExpression(*conflict.condition, ctx))) {
			return false;
		}
	}
	return RewritePolicyExpressions(insert.returning_list, ctx);
}

bool RewritePolicyUpdate(UpdateQueryNode &update, PolicyRewriteContext &ctx) {
	return CheckWriteTarget(update.table, {TriggerEventType::UPDATE_EVENT}, ctx) &&
	       (!update.from_table || RewritePolicyTableRef(update.from_table, ctx)) &&
	       RewritePolicySet(update.set_info, ctx) && RewritePolicyExpressions(update.returning_list, ctx);
}

bool RewritePolicyDelete(DeleteQueryNode &del, PolicyRewriteContext &ctx) {
	if (!CheckWriteTarget(del.table, {TriggerEventType::DELETE_EVENT}, ctx)) {
		return false;
	}
	for (auto &source : del.using_clauses) {
		if (!RewritePolicyTableRef(source, ctx)) {
			return false;
		}
	}
	return (!del.condition || RewritePolicyExpression(*del.condition, ctx)) &&
	       RewritePolicyExpressions(del.returning_list, ctx);
}

bool RewritePolicyMerge(MergeQueryNode &merge, PolicyRewriteContext &ctx) {
	if (!CheckWriteTarget(
	        merge.target,
	        {TriggerEventType::INSERT_EVENT, TriggerEventType::UPDATE_EVENT, TriggerEventType::DELETE_EVENT}, ctx) ||
	    !RewritePolicyTableRef(merge.source, ctx) ||
	    (merge.join_condition && !RewritePolicyExpression(*merge.join_condition, ctx))) {
		return false;
	}
	for (auto &entry : merge.actions) {
		for (auto &action : entry.second) {
			if ((action->condition && !RewritePolicyExpression(*action->condition, ctx)) ||
			    !RewritePolicySet(action->update_info, ctx) || !RewritePolicyExpressions(action->expressions, ctx)) {
				return false;
			}
		}
	}
	return RewritePolicyExpressions(merge.returning_list, ctx);
}

bool RewritePolicyCopy(CopyInfo &copy, PolicyRewriteContext &ctx) {
	if (copy.select_statement) {
		if (!RewritePolicyQueryNode(*copy.select_statement, ctx)) {
			return false;
		}
	} else {
		// COPY names its table outside any query, in both directions, so there is no place to put a row filter.
		const auto events =
		    copy.is_from ? vector<TriggerEventType> {TriggerEventType::INSERT_EVENT} : vector<TriggerEventType>();
		if (!CheckWriteTarget(copy.GetQualifiedName(), events, ctx)) {
			return false;
		}
	}
	for (auto &option : copy.parsed_options) {
		if (option.second && !RewritePolicyExpression(*option.second, ctx)) {
			return false;
		}
	}
	return !copy.file_path_expression || RewritePolicyExpression(*copy.file_path_expression, ctx);
}

bool RewritePolicyStatement(SQLStatement &statement, PolicyRewriteContext &ctx) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		return RewritePolicySelect(statement.Cast<SelectStatement>(), ctx);
	case StatementType::INSERT_STATEMENT:
		return RewritePolicyQueryNode(*statement.Cast<InsertStatement>().node, ctx);
	case StatementType::UPDATE_STATEMENT:
		return RewritePolicyQueryNode(*statement.Cast<UpdateStatement>().node, ctx);
	case StatementType::DELETE_STATEMENT:
		return RewritePolicyQueryNode(*statement.Cast<DeleteStatement>().node, ctx);
	case StatementType::MERGE_INTO_STATEMENT:
		return RewritePolicyQueryNode(*statement.Cast<MergeIntoStatement>().node, ctx);
	case StatementType::COPY_STATEMENT:
		return RewritePolicyCopy(*statement.Cast<CopyStatement>().info, ctx);
	default:
		ctx.Reject("policy enforcement cannot inspect this kind of statement");
		return false;
	}
}

//! A rewritten write runs from its printed text, so that text has to mean what was inspected.
bool PrintsFaithfully(const SQLStatement &statement, const string &sql) {
	try {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		return parser.statements.size() == 1 && parser.statements[0]->type == statement.type &&
		       parser.statements[0]->ToString() == sql;
	} catch (...) {
		return false;
	}
}

bool RewritePolicyQueryNode(QueryNode &node, PolicyRewriteContext &ctx) {
	struct CteScope {
		vector<string> &names;
		idx_t size;
		~CteScope() {
			names.resize(size);
		}
	} scope {ctx.cte_names, ctx.cte_names.size()};
	for (auto &entry : node.cte_map.map) {
		if (!entry.second || !entry.second->query_node || !RewritePolicyQueryNode(*entry.second->query_node, ctx)) {
			if (!ctx.deny_unauthenticated) {
				ctx.Reject("policy enforcement could not inspect a common table expression");
			}
			return false;
		}
		if (!RewritePolicyExpressions(entry.second->key_targets, ctx) ||
		    !RewritePolicyExpressions(entry.second->payload_aggregates, ctx)) {
			return false;
		}
		// DuckDB binds a non-recursive definition with only preceding CTEs
		// visible. Its own name (and later names) may still refer to base tables.
		ctx.cte_names.push_back(entry.first.GetIdentifierName());
	}
	switch (node.type) {
	case QueryNodeType::SELECT_NODE: {
		auto &select = node.Cast<SelectNode>();
		if (select.from_table && !RewritePolicyTableRef(select.from_table, ctx)) {
			return false;
		}
		for (auto &expression : select.select_list) {
			if (expression && !RewritePolicyExpression(*expression, ctx)) {
				return false;
			}
		}
		for (auto &expression : select.groups.group_expressions) {
			if (expression && !RewritePolicyExpression(*expression, ctx)) {
				return false;
			}
		}
		if ((select.where_clause && !RewritePolicyExpression(*select.where_clause, ctx)) ||
		    (select.having && !RewritePolicyExpression(*select.having, ctx)) ||
		    (select.qualify && !RewritePolicyExpression(*select.qualify, ctx))) {
			return false;
		}
		return RewritePolicyModifiers(node, ctx);
	}
	case QueryNodeType::SET_OPERATION_NODE: {
		auto &setop = node.Cast<SetOperationNode>();
		for (auto &child : setop.children) {
			if (!child || !RewritePolicyQueryNode(*child, ctx)) {
				return false;
			}
		}
		return RewritePolicyModifiers(node, ctx);
	}
	case QueryNodeType::INSERT_QUERY_NODE:
		return RewritePolicyInsert(node.Cast<InsertQueryNode>(), ctx) && RewritePolicyModifiers(node, ctx);
	case QueryNodeType::UPDATE_QUERY_NODE:
		return RewritePolicyUpdate(node.Cast<UpdateQueryNode>(), ctx) && RewritePolicyModifiers(node, ctx);
	case QueryNodeType::DELETE_QUERY_NODE:
		return RewritePolicyDelete(node.Cast<DeleteQueryNode>(), ctx) && RewritePolicyModifiers(node, ctx);
	case QueryNodeType::MERGE_QUERY_NODE:
		return RewritePolicyMerge(node.Cast<MergeQueryNode>(), ctx) && RewritePolicyModifiers(node, ctx);
	default:
		ctx.Reject("policy enforcement rejects an unsupported query form");
		return false;
	}
}

//! Parse a handler and put policies into every protected table it reads. A handler that touches none keeps its own
//! text. Callers receive an explicit error when a statement cannot be inspected or writes to a protected table.
bool RewriteHandlerWithPoliciesAst(DatabaseInstance &db, const string &handler_sql, bool authenticated,
                                   bool &deny_unauthenticated, string &policy_error, string &rewritten_sql) {
	deny_unauthenticated = false;
	policy_error.clear();
	auto &state = QuackapiState::Get(db);
	auto rap_bindings = state.SnapshotRowAccessBindings();
	auto mask_bindings = state.SnapshotMaskingBindings();
	if (rap_bindings.empty() && mask_bindings.empty()) {
		rewritten_sql = handler_sql;
		return true;
	}
	PolicyRewriteContext ctx(db, rap_bindings, mask_bindings, authenticated);
	try {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(handler_sql);
		if (parser.statements.size() != 1) {
			ctx.Reject("policy enforcement supports one statement per handler");
		} else {
			auto &statement = *parser.statements[0];
			ctx.con.context->RunFunctionInTransaction([&]() {
				if (!RewritePolicyStatement(statement, ctx) && ctx.error.empty() && !ctx.deny_unauthenticated) {
					ctx.Reject("policy enforcement could not inspect the statement");
				}
			});
			rewritten_sql = ctx.rewritten ? statement.ToString() : handler_sql;
			if (ctx.rewritten && statement.type != StatementType::SELECT_STATEMENT &&
			    !PrintsFaithfully(statement, rewritten_sql)) {
				ctx.Reject("policy enforcement could not print the rewritten statement");
			}
		}
	} catch (...) {
		ctx.Reject("policy enforcement could not parse handler SQL");
	}
	deny_unauthenticated = ctx.deny_unauthenticated;
	policy_error = ctx.error;
	if (!policy_error.empty() && !authenticated) {
		deny_unauthenticated = true;
	}
	if (policy_error.empty() && !deny_unauthenticated) {
		return true;
	}
	// The client only learns that a policy refused the request; the reason is for whoever wrote the handler.
	fprintf(stderr, "quackapi: policy refused a handler: %s: %s\n",
	        policy_error.empty() ? "a protected table needs a login" : policy_error.c_str(), handler_sql.c_str());
	rewritten_sql = handler_sql;
	return true;
}

bool QuackapiGetTableWritePolicy(DatabaseInstance &db, const string &table_name, TriggerEventType event,
                                 bool authenticated, QuackapiTablePolicy &policy) {
	auto &state = QuackapiState::Get(db);
	auto rap_bindings = state.SnapshotRowAccessBindings();
	auto mask_bindings = state.SnapshotMaskingBindings();
	if (rap_bindings.empty() && mask_bindings.empty()) {
		return true;
	}
	PolicyRewriteContext ctx(db, rap_bindings, mask_bindings, authenticated);
	bool allowed = false;
	ctx.con.context->RunFunctionInTransaction([&]() {
		auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_ENTRY, QualifiedName(Identifier(table_name)));
		if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
			ctx.Reject("policy enforcement could not resolve the table a statement writes to");
			return;
		}
		allowed = FindTablePolicy(ctx, PolicyRewriteContext::IdentityOf(*entry), policy) &&
		          CheckTriggers(entry->Cast<TableCatalogEntry>(), {event}, ctx);
	});
	if (!allowed) {
		// As for a handler: the client only learns that a policy refused the request.
		fprintf(stderr, "quackapi: policy refused a write to %s: %s\n", table_name.c_str(),
		        ctx.error.empty() ? "a protected table needs a login" : ctx.error.c_str());
	}
	return allowed;
}

bool HandlerTouchesPoliciedTable(DatabaseInstance &db, const string &handler_sql) {
	bool deny_unauthenticated = false;
	string policy_error;
	string rewritten;
	RewriteHandlerWithPoliciesAst(db, handler_sql, false, deny_unauthenticated, policy_error, rewritten);
	return deny_unauthenticated || !policy_error.empty();
}

string RewriteHandlerWithPolicies(DatabaseInstance &db, const string &handler_sql, bool authenticated,
                                  bool &deny_unauthenticated, string &policy_error) {
	string parsed_rewrite;
	RewriteHandlerWithPoliciesAst(db, handler_sql, authenticated, deny_unauthenticated, policy_error, parsed_rewrite);
	return parsed_rewrite;
}

PolicyDdlParserExtension::PolicyDdlParserExtension() {
	parse_function = QuackapiTokenParse<PolicyDdlParse>;
	plan_function = PolicyDdlPlan;
}

TableFunction GetApplyPolicyFunction() {
	return MakeApplyPolicyFunction();
}

TableFunction GetQuackapiPoliciesFunction() {
	return TableFunction("quackapi_policies", {}, PoliciesExec, PoliciesBind, PoliciesInit);
}

} // namespace duckdb
