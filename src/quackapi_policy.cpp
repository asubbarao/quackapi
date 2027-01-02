#include "quackapi_policy.hpp"

#include <algorithm>
#include <functional>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/trigger_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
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
#include "duckdb/parser/parsed_data/alter_database_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_dependencies.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"
#include "quackapi_script.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

string QuackapiPolicyRequestParameter(const string &expression) {
	string found;
	QuackapiReplaceParameters(expression, [&](const string &parameter) {
		if (found.empty() && !StringUtil::StartsWith(StringUtil::Lower(parameter), "claims_")) {
			found = "$" + parameter;
		}
		return string();
	});
	if (found.empty()) {
		for (auto &token : Parser::Tokenize(expression)) {
			if (expression[token.start] == '?') {
				return "?";
			}
		}
	}
	return found;
}

namespace {

bool IsIdentStart(char c) {
	return StringUtil::CharacterIsAlpha(c) || c == '_';
}

bool IsIdentChar(char c) {
	return StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) || c == '_';
}

//! Takes the type off the front of `rest`: any that DuckDB has. Empty when there is none.
string PolicyType(string &rest) {
	auto type = QuackapiTakeParamType(rest);
	const bool plain = std::all_of(type.begin(), type.end(), IsIdentChar);
	return plain ? QuackapiCanonicalTypeName(StringUtil::Upper(type)) : type;
}

//! <column> [<type>] [, ...]. Returns an error message, or an empty string.
string ParseColList(string list, vector<string> &names, vector<string> &types) {
	case_insensitive_set_t seen;
	while (true) {
		string name;
		if (!QuackapiConsumeIdentifier(list, name)) {
			return "expected a column name";
		}
		if (!seen.insert(name).second) {
			return "column \"" + name + "\" is there twice";
		}
		names.push_back(name);
		types.push_back(PolicyType(list));
		if (list.empty()) {
			return string();
		}
		if (list[0] != ',') {
			return "expected a comma, not \"" + list + "\"";
		}
		list = QuackapiTrim(list.substr(1));
	}
}

// `physical_relation` is built from parsed catalog/schema/table identifiers. It
// is deliberately not reconstructed from route text, so an attached catalog or
// quoted identifier cannot silently target a different object.
string BuildSecureSubqueryQuoted(const string &physical_relation, const string &where_expr_or_empty,
                                 const vector<std::pair<string, string>> &masked_cols) {
	// The barrier marks the filter for SecurePolicies. It covers masks too: only rows that all pass a filter show
	// their statistics.
	auto where_sql =
	    " WHERE __internal_barrier((" + (where_expr_or_empty.empty() ? "true" : where_expr_or_empty) + ")::BOOLEAN)";
	if (masked_cols.empty()) {
		return "SELECT * FROM " + physical_relation + where_sql;
	}
	vector<string> replacements;
	for (auto &masked : masked_cols) {
		replacements.push_back("(" + masked.second + ") AS " + QuackapiQuoteIdentifier(masked.first));
	}
	// REPLACE keeps each column in its place, which CSV files, UNION and INSERT ... SELECT * go by.
	return "SELECT * REPLACE (" + QuackapiJoinNames(replacements) + ") FROM " + physical_relation + where_sql;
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
				if (StringUtil::CIEquals(token, from[j])) {
					out += QuackapiQuoteIdentifier(to[j]);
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
				if (StringUtil::CIEquals(token, from[j])) {
					out += QuackapiQuoteIdentifier(to[j]);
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

//===--------------------------------------------------------------------===//
// Statements
//===--------------------------------------------------------------------===//

//! CREATE / DROP ROW ACCESS POLICY, CREATE / DROP MASKING POLICY and their ALTER TABLE bindings.
struct PolicyStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_policy";

	enum class Action : uint8_t {
		CREATE_ROW,
		CREATE_MASK,
		DROP_ROW,
		DROP_MASK,
		BIND_ROW,
		UNBIND_ROW,
		BIND_MASK,
		UNBIND_MASK
	};

	Action action;
	bool or_replace = false;
	string name;
	string value_type;          // masking ON <type>
	vector<string> arg_columns; // row access policy signature / ON columns of its binding
	vector<string> arg_types;   // parallel to arg_columns, empty where no type was given
	string expression;
	string table_name;
	string column_name; // masking binding

	string ToString() const {
		return "POLICY " + name;
	}
	string Apply(ClientContext &context);
};

using PolicyAction = PolicyStatement::Action;

ParserExtensionParseResult PolicyParsed(PolicyStatement statement) {
	return QuackapiStatement<PolicyStatement>::Parsed(std::move(statement));
}

//! USING (<expr>) at the end of a CREATE. `after` is the clause before it, for the error message.
string ParseUsing(string &rest, const string &after, string &expression) {
	if (!QuackapiConsumeKeyword(rest, "USING")) {
		return "Expected USING (<expr>) after " + after;
	}
	if (!QuackapiConsumeParens(rest, expression)) {
		return "Expected USING (<expr>)";
	}
	if (expression.empty()) {
		return "USING expression must not be empty";
	}
	return rest.empty() ? string() : "Unexpected tokens after USING (...)";
}

//! <name> AS (<cols>) RETURNS BOOLEAN USING (<expr>)
string ParseCreateRowPolicy(string &rest, PolicyStatement &statement) {
	auto error = QuackapiConsumeName(rest, "CREATE ROW ACCESS POLICY", statement.name);
	if (!error.empty()) {
		return error;
	}
	if (rest.empty()) {
		return "CREATE ROW ACCESS POLICY <name> AS (<cols>) RETURNS BOOLEAN USING (<expr>)";
	}
	string columns;
	if (!QuackapiConsumeKeyword(rest, "AS") || !QuackapiConsumeParens(rest, columns)) {
		return "Expected AS (<cols>) after policy name";
	}
	error = ParseColList(columns, statement.arg_columns, statement.arg_types);
	if (!error.empty()) {
		return "ROW ACCESS POLICY AS (...): " + error;
	}
	if (!QuackapiConsumeKeyword(rest, "RETURNS")) {
		return "Expected RETURNS BOOLEAN after AS (...)";
	}
	if (!QuackapiConsumeKeyword(rest, "BOOLEAN") && !QuackapiConsumeKeyword(rest, "BOOL")) {
		return "ROW ACCESS POLICY must RETURNS BOOLEAN";
	}
	return ParseUsing(rest, "RETURNS BOOLEAN", statement.expression);
}

//! <name> ON <type> USING (<expr>)
string ParseCreateMaskingPolicy(string &rest, PolicyStatement &statement) {
	auto error = QuackapiConsumeName(rest, "CREATE MASKING POLICY", statement.name);
	if (!error.empty()) {
		return error;
	}
	if (rest.empty()) {
		return "CREATE MASKING POLICY <name> ON <type> USING (<expr>)";
	}
	if (!QuackapiConsumeKeyword(rest, "ON")) {
		return "Expected ON <type> after masking policy name";
	}
	statement.value_type = PolicyType(rest);
	if (statement.value_type.empty() || rest.empty()) {
		return "Expected ON <type> USING (<expr>)";
	}
	return ParseUsing(rest, "ON <type>", statement.expression);
}

//! ALTER TABLE <table> followed by one of
//!   ADD [OR REPLACE] ROW ACCESS POLICY <policy> ON (<cols>)
//!   DROP ROW ACCESS POLICY <policy>
//!   MODIFY|ALTER COLUMN <column> SET MASKING POLICY <policy>
//!   MODIFY|ALTER COLUMN <column> UNSET|DROP MASKING POLICY
//! Every other ALTER TABLE is DuckDB's.
ParserExtensionParseResult ParseAlterTable(string rest) {
	auto tokens = Parser::Tokenize(rest);
	if (tokens.empty()) {
		return ParserExtensionParseResult();
	}
	idx_t name_tokens = 1;
	while (name_tokens + 1 < tokens.size() && rest[tokens[name_tokens].start] == '.') {
		name_tokens += 2;
	}
	auto name_end = name_tokens < tokens.size() ? tokens[name_tokens].start : rest.size();
	QualifiedName table;
	string name_error;
	if (!QualifiedName::TryParse(QuackapiTrim(rest.substr(0, name_end)), table, name_error)) {
		return ParserExtensionParseResult();
	}
	rest = QuackapiTrim(rest.substr(name_end));

	PolicyStatement statement;
	string error;
	statement.table_name = table.ToString();
	if (QuackapiConsumePrefix(rest, "DROP ROW ACCESS POLICY")) {
		statement.action = PolicyAction::UNBIND_ROW;
		error = QuackapiConsumeLastName(rest, "ALTER TABLE … DROP ROW ACCESS POLICY", statement.name);
		return error.empty() ? PolicyParsed(std::move(statement)) : ParserExtensionParseResult(error);
	}
	if (QuackapiConsumePrefix(rest, "MODIFY COLUMN") || QuackapiConsumePrefix(rest, "ALTER COLUMN")) {
		if (!QuackapiConsumeIdentifier(rest, statement.column_name)) {
			return ParserExtensionParseResult();
		}
		if (QuackapiConsumeKeyword(rest, "SET MASKING POLICY")) {
			statement.action = PolicyAction::BIND_MASK;
			statement.or_replace = true; // SET replaces
			error = QuackapiConsumeLastName(rest, "SET MASKING POLICY", statement.name);
			return error.empty() ? PolicyParsed(std::move(statement)) : ParserExtensionParseResult(error);
		}
		if (QuackapiConsumeKeyword(rest, "UNSET MASKING POLICY") ||
		    QuackapiConsumeKeyword(rest, "DROP MASKING POLICY")) {
			statement.action = PolicyAction::UNBIND_MASK;
			return PolicyParsed(std::move(statement));
		}
		return ParserExtensionParseResult();
	}
	statement.or_replace = QuackapiConsumePrefix(rest, "ADD OR REPLACE ROW ACCESS POLICY");
	if (!statement.or_replace && !QuackapiConsumePrefix(rest, "ADD ROW ACCESS POLICY")) {
		return ParserExtensionParseResult();
	}
	statement.action = PolicyAction::BIND_ROW;
	error = QuackapiConsumeName(rest, "ADD ROW ACCESS POLICY", statement.name);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	string columns;
	if (!QuackapiConsumeKeyword(rest, "ON") || !QuackapiConsumeParens(rest, columns)) {
		return ParserExtensionParseResult("Expected ON (<cols>) after policy name");
	}
	error = ParseColList(columns, statement.arg_columns, statement.arg_types);
	if (!error.empty()) {
		return ParserExtensionParseResult("ON (...): " + error);
	}
	if (!rest.empty()) {
		return ParserExtensionParseResult("Unexpected tokens after ON (...)");
	}
	return PolicyParsed(std::move(statement));
}

ParserExtensionParseResult PolicyDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	if (QuackapiConsumePrefix(rest, "ALTER TABLE")) {
		return ParseAlterTable(rest);
	}

	PolicyStatement statement;
	string error;
	if (QuackapiConsumePrefix(rest, "DROP ROW ACCESS POLICY")) {
		statement.action = PolicyAction::DROP_ROW;
		error = QuackapiConsumeLastName(rest, "DROP ROW ACCESS POLICY", statement.name);
	} else if (QuackapiConsumePrefix(rest, "DROP MASKING POLICY")) {
		statement.action = PolicyAction::DROP_MASK;
		error = QuackapiConsumeLastName(rest, "DROP MASKING POLICY", statement.name);
	} else if (QuackapiConsumeCreate(rest, "ROW ACCESS POLICY", statement.or_replace)) {
		statement.action = PolicyAction::CREATE_ROW;
		error = ParseCreateRowPolicy(rest, statement);
	} else if (QuackapiConsumeCreate(rest, "MASKING POLICY", statement.or_replace)) {
		statement.action = PolicyAction::CREATE_MASK;
		error = ParseCreateMaskingPolicy(rest, statement);
	} else {
		return ParserExtensionParseResult();
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return PolicyParsed(std::move(statement));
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

//! The routes and other handlers that every request to is refused because of the policies.
vector<string> StoppedHandlers(ClientContext &context) {
	vector<string> stopped;
	Connection requests(*context.db);
	for (auto &handler : QuackapiRegisteredHandlers(*context.db)) {
		string sql, error;
		if (!QuackapiRequestSql(requests, handler, true, sql, error) && StringUtil::StartsWith(error, "answers 403")) {
			stopped.push_back(handler.name);
		}
	}
	return stopped;
}

//! Binds a policy and says which handlers it stops.
string BindAndDescribe(ClientContext &context, const string &message, const std::function<void()> &bind) {
	if (QuackapiStaging::Current(*context.db)) {
		// quackapi_load() checks every handler once all of the file has run.
		bind();
		return message;
	}
	auto before = StoppedHandlers(context);
	bind();
	vector<string> stopped;
	for (auto &name : StoppedHandlers(context)) {
		if (std::find(before.begin(), before.end(), name) == before.end()) {
			stopped.push_back(name);
		}
	}
	return stopped.empty() ? message
	                       : message + ". These now answer 403, see quackapi_check(): " + QuackapiJoinNames(stopped);
}

//! What a policy is bound to: the table, with the columns under the names the catalog has. Throws when either does not
//! exist, because a policy on a misspelled name would leave the real table open.
TableCatalogEntry &BoundTable(ClientContext &context, const string &table_name, vector<string> &columns) {
	QualifiedName name;
	string error;
	optional_ptr<CatalogEntry> entry;
	if (QualifiedName::TryParse(table_name, name, error)) {
		entry = LookupAsBinder(context, CatalogType::TABLE_ENTRY, name);
	}
	if (!entry) {
		throw InvalidInputException("Table \"%s\" does not exist", table_name);
	}
	if (entry->type != CatalogType::TABLE_ENTRY) {
		throw InvalidInputException("\"%s\" is a view. A policy belongs to a table that a view reads", table_name);
	}
	auto &table = entry->Cast<TableCatalogEntry>();
	for (auto &column : columns) {
		if (!table.ColumnExists(Identifier(column))) {
			throw InvalidInputException("Table \"%s\" has no column \"%s\"", table_name, column);
		}
		column = table.GetColumn(Identifier(column)).Name().GetIdentifierName();
	}
	return table;
}

//! Plans the query that a request would run on a table with this policy. `columns` are SQL expressions for its columns.
//! Everything a handler could trip over is found here: syntax, names, types.
void CheckPolicy(ClientContext &context, const string &title, const vector<string> &columns, const string &row_filter,
                 const vector<std::pair<string, string>> &masks) {
	auto with_claims = [&](const string &expression) {
		return QuackapiReplaceParameters(expression, [](const string &) { return "CAST(NULL AS VARCHAR)"; });
	};
	auto masked = masks;
	for (auto &mask : masked) {
		mask.second = with_claims(mask.second);
	}
	const auto relation = "(SELECT " + StringUtil::Join(columns, ", ") + ")";
	QuackapiCheckConnection connection(*context.db);
	auto &con = *connection;
	auto check = [&](const string &sql) {
		auto prepared = con.Prepare(sql);
		if (prepared->HasError()) {
			throw InvalidInputException("%s: %s", title, prepared->GetErrorObject().RawMessage());
		}
		return prepared;
	};
	check(BuildSecureSubqueryQuoted(relation, with_claims(row_filter), masked));
	if (row_filter.empty()) {
		return;
	}
	const auto type = check("SELECT (" + with_claims(row_filter) + ") FROM " + relation)->GetTypes()[0];
	if (type.id() != LogicalTypeId::BOOLEAN && type.id() != LogicalTypeId::SQLNULL) {
		throw InvalidInputException("%s: USING has to be a BOOLEAN, and this is a %s", title, type.ToString());
	}
}

string TypedNull(const string &type, const string &column) {
	return "CAST(NULL AS " + type + ") AS " + QuackapiQuoteIdentifier(column);
}

void CheckNewPolicy(ClientContext &context, const string &title, const string &expression, const vector<string> &names,
                    const vector<string> &types, bool mask) {
	auto parameter = QuackapiPolicyRequestParameter(expression);
	if (!parameter.empty()) {
		throw InvalidInputException("%s can use its columns and $claims_*, not %s, which a request could set", title,
		                            parameter);
	}
	vector<string> columns;
	for (idx_t i = 0; i < names.size(); i++) {
		if (types[i].empty()) {
			// Only the table it is bound to says what its columns are.
			Parser::GetBuiltinParser().ParseExpressionList(expression);
			return;
		}
		TransformStringToLogicalType(types[i], context);
		columns.push_back(TypedNull(types[i], names[i]));
	}
	if (mask) {
		CheckPolicy(context, title, columns, string(), {{names[0], expression}});
	} else {
		CheckPolicy(context, title, columns, expression, {});
	}
}

//! A policy written for one type and bound to another fails or lies only once a request comes.
void CheckColumnType(ClientContext &context, const string &title, const TableCatalogEntry &table, const string &column,
                     const string &declared) {
	if (declared.empty()) {
		return;
	}
	auto &type = table.GetColumn(Identifier(column)).Type();
	auto wanted = TransformStringToLogicalType(declared, context);
	if ((type.IsNumeric() && wanted.IsNumeric()) || CastFunctionSet::ImplicitCastCost(context, type, wanted) >= 0) {
		return;
	}
	throw InvalidInputException("%s is for %s columns, and \"%s\" of \"%s\" is %s", title, declared, column,
	                            table.name.GetIdentifierName(), type.ToString());
}

//! Every column of the table, as something to plan a policy on. The table itself may be new in this transaction, which
//! no other connection sees.
vector<string> ColumnsOf(const TableCatalogEntry &table) {
	vector<string> columns;
	for (auto &column : table.GetColumns().Logical()) {
		columns.push_back(TypedNull(column.Type().ToString(), column.Name().GetIdentifierName()));
	}
	return columns;
}

void CheckRowBinding(ClientContext &context, const QuackapiRowAccessPolicy &policy, const string &table_name,
                     vector<string> &columns) {
	const auto title = "Row access policy \"" + policy.name + "\"";
	auto &table = BoundTable(context, table_name, columns);
	if (policy.arg_columns.size() != columns.size()) {
		return; // BindRowAccessPolicy refuses it
	}
	for (idx_t i = 0; i < columns.size(); i++) {
		// Claims are text, so comparing a number with one as text is common, and works.
		if (!StringUtil::CIEquals(policy.arg_types[i], "VARCHAR")) {
			CheckColumnType(context, title, table, columns[i], policy.arg_types[i]);
		}
	}
	CheckPolicy(context, title + " on \"" + table_name + "\"", ColumnsOf(table),
	            ReplacePolicyIdentifiers(policy.expression, policy.arg_columns, columns), {});
}

void CheckMaskBinding(ClientContext &context, const QuackapiMaskingPolicy &policy, const string &table_name,
                      string &column) {
	const auto title = "Masking policy \"" + policy.name + "\"";
	vector<string> columns {column};
	auto &table = BoundTable(context, table_name, columns);
	column = columns[0];
	CheckColumnType(context, title, table, column, policy.value_type);
	CheckPolicy(context, title + " on \"" + table_name + "\"", ColumnsOf(table), string(),
	            {{column, ReplacePolicyIdentifiers(policy.expression, {"val"}, columns)}});
}

string PolicyStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (!table_name.empty()) {
		table_name = PolicyTableName(context, table_name);
	}
	switch (action) {
	case Action::CREATE_ROW: {
		CheckNewPolicy(context, "Row access policy \"" + name + "\"", expression, arg_columns, arg_types, false);
		const QuackapiRowAccessPolicy policy {name, arg_columns, arg_types, expression};
		state.Add(policy, or_replace);
		return StringUtil::Format("Row access policy %s", name);
	}
	case Action::CREATE_MASK:
		CheckNewPolicy(context, "Masking policy \"" + name + "\"", expression, {"val"}, {value_type}, true);
		state.Add(QuackapiMaskingPolicy {name, value_type, expression}, or_replace);
		return StringUtil::Format("Masking policy %s ON %s", name, value_type);
	case Action::DROP_ROW:
		if (!state.Drop<QuackapiRowAccessPolicy>(name)) {
			throw InvalidInputException("Row access policy \"%s\" does not exist", name);
		}
		return StringUtil::Format("Dropped row access policy %s", name);
	case Action::DROP_MASK:
		if (!state.Drop<QuackapiMaskingPolicy>(name)) {
			throw InvalidInputException("Masking policy \"%s\" does not exist", name);
		}
		return StringUtil::Format("Dropped masking policy %s", name);
	case Action::BIND_ROW: {
		QuackapiRowAccessPolicy policy;
		if (state.Find(name, policy)) {
			CheckRowBinding(context, policy, table_name, arg_columns);
		}
		return BindAndDescribe(context, StringUtil::Format("Bound row access policy %s on %s", name, table_name),
		                       [&]() {
			                       state.Add(QuackapiRowAccessBinding {table_name, name, arg_columns}, or_replace);
		                       });
	}
	case Action::UNBIND_ROW:
		if (state.DropWhere<QuackapiRowAccessBinding>([&](const QuackapiRowAccessBinding &binding) {
			    return StringUtil::CIEquals(binding.table_name, table_name) &&
			           (name.empty() || QuackapiSameName(binding.policy_name, name));
		    }) == 0) {
			throw InvalidInputException("Table \"%s\" has no row access policy \"%s\"", table_name, name);
		}
		return StringUtil::Format("Dropped row access policy %s from %s", name, table_name);
	case Action::BIND_MASK: {
		QuackapiMaskingPolicy policy;
		if (state.Find(name, policy)) {
			CheckMaskBinding(context, policy, table_name, column_name);
		}
		return BindAndDescribe(
		    context, StringUtil::Format("Set masking policy %s on %s.%s", name, table_name, column_name), [&]() {
			    state.Add(QuackapiMaskingBinding {table_name, column_name, name}, or_replace);
		    });
	}
	case Action::UNBIND_MASK:
		if (state.DropWhere<QuackapiMaskingBinding>([&](const QuackapiMaskingBinding &binding) {
			    return StringUtil::CIEquals(binding.table_name, table_name) &&
			           StringUtil::CIEquals(binding.column_name, column_name);
		    }) == 0) {
			throw InvalidInputException("Column \"%s\".\"%s\" has no masking policy", table_name, column_name);
		}
		return StringUtil::Format("Unset masking policy on %s.%s", table_name, column_name);
	}
	throw InternalException("Unknown policy action");
}

//===--------------------------------------------------------------------===//
// quackapi_policies()
//===--------------------------------------------------------------------===//

struct PolicyEntry {
	string name;
	string kind;
	string signature;
	string expression;
	string bound_table;
	string bound_columns;
};

//! One entry per binding, or one with empty bound_* for a policy that is not bound.
vector<PolicyEntry> SnapshotPolicyEntries(ClientContext &context, const vector<Value> &) {
	auto &state = QuackapiState::Get(*context.db);
	vector<PolicyEntry> entries;
	auto row_bindings = state.Snapshot<QuackapiRowAccessBinding>();
	for (auto &policy : state.Snapshot<QuackapiRowAccessPolicy>()) {
		vector<string> arguments;
		for (idx_t i = 0; i < policy.arg_columns.size(); i++) {
			auto &type = policy.arg_types[i];
			arguments.push_back(policy.arg_columns[i] + (type.empty() ? "" : " " + type));
		}
		PolicyEntry entry {policy.name,       "ROW_ACCESS", "(" + QuackapiJoinNames(arguments) + ") RETURNS BOOLEAN",
		                   policy.expression, "",           ""};
		auto unbound = entries.size();
		for (auto &binding : row_bindings) {
			if (binding.policy_name == policy.name) {
				entry.bound_table = binding.table_name;
				entry.bound_columns = QuackapiJoinNames(binding.columns);
				entries.push_back(entry);
			}
		}
		if (entries.size() == unbound) {
			entries.push_back(entry);
		}
	}
	auto mask_bindings = state.Snapshot<QuackapiMaskingBinding>();
	for (auto &policy : state.Snapshot<QuackapiMaskingPolicy>()) {
		PolicyEntry entry {policy.name, "MASKING", "ON " + policy.value_type, policy.expression, "", ""};
		auto unbound = entries.size();
		for (auto &binding : mask_bindings) {
			if (binding.policy_name == policy.name) {
				entry.bound_table = binding.table_name;
				entry.bound_columns = binding.column_name;
				entries.push_back(entry);
			}
		}
		if (entries.size() == unbound) {
			entries.push_back(entry);
		}
	}
	return entries;
}

} // namespace

//===--------------------------------------------------------------------===//
// Enforcement rewrite
//===--------------------------------------------------------------------===//

//! Full name of a catalog relation: database, schema path, name. It comes from the catalog entry, never from how a
//! handler or a policy spelled the name.
using PolicyTableIdentity = QualifiedName;

bool SameCatalogIdentifier(const string &left, const string &right) {
	return StringUtil::Lower(left) == StringUtil::Lower(right);
}

string QuotePolicyTableIdentity(const PolicyTableIdentity &identity) {
	string result;
	for (auto &part : identity.Path()) {
		result += (result.empty() ? "" : ".") + QuackapiQuoteIdentifier(part.GetIdentifierName());
	}
	return result;
}

struct PolicyRewriteContext {
	DatabaseInstance &db;
	//! Of its own, except while a file is loaded: then it sees the tables and macros of that file.
	unique_ptr<Connection> own_connection;
	Connection &con;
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
	unordered_map<string, vector<PolicyTableIdentity>> binding_identities;
	//! The caller's own database, where `con` resolves names. Empty without one.
	string tenant_database;

	//! Whether a policy bound to `table_name` protects the table `identity`. Check `error` afterwards.
	bool Protects(const string &table_name, const PolicyTableIdentity &identity) {
		auto found = binding_identities.find(table_name);
		if (found == binding_identities.end()) {
			found = binding_identities.emplace(table_name, BoundTables(table_name)).first;
		}
		return std::find(found->second.begin(), found->second.end(), identity) != found->second.end();
	}

	//! A binding whose table is gone matches nothing.
	vector<PolicyTableIdentity> BoundTables(const string &table_name) {
		vector<PolicyTableIdentity> tables;
		QualifiedName name;
		string parse_error;
		if (!QualifiedName::TryParse(table_name, name, parse_error)) {
			Reject("policy binding has an invalid catalog identity");
			return tables;
		}
		auto look_up = [&](ClientContext &context, const QualifiedName &table) {
			auto entry = LookupAsBinder(context, CatalogType::TABLE_ENTRY, table);
			if (entry) {
				tables.push_back(IdentityOf(*entry));
			}
		};
		if (tenant_database.empty()) {
			look_up(*con.context, name);
			return tables;
		}
		// The name was bound in the shared database, and still means the table there.
		Connection shared(db);
		shared.context->RunFunctionInTransaction([&]() { look_up(*shared.context, name); });
		// Every tenant has the same tables: a policy on one tenant's table, or on a name without a database, holds
		// for this tenant's table of that name too.
		auto path = name.Path();
		if (path.size() > 1 && QuackapiIsTenantDatabase(path[0].GetIdentifierName())) {
			path.pop_back();
			path[0] = Identifier(tenant_database);
			look_up(*con.context, name.WithQualification(std::move(path)));
		} else if (path.size() < 3) {
			look_up(*con.context, name);
		}
		return tables;
	}

	static PolicyTableIdentity IdentityOf(CatalogEntry &entry) {
		return entry.ParentSchema().GetQualifiedName(entry.name);
	}

	PolicyRewriteContext(DatabaseInstance &db_p, const vector<QuackapiRowAccessBinding> &rap_bindings_p,
	                     const vector<QuackapiMaskingBinding> &mask_bindings_p, bool authenticated_p,
	                     const string &tenant_database_p)
	    : db(db_p),
	      own_connection(QuackapiStaging::Current(db_p) && tenant_database_p.empty() ? nullptr
	                                                                                 : make_uniq<Connection>(db_p)),
	      con(own_connection ? *own_connection : QuackapiStaging::Current(db_p)->connection),
	      rap_bindings(rap_bindings_p), mask_bindings(mask_bindings_p), authenticated(authenticated_p),
	      tenant_database(tenant_database_p) {
		QuackapiEnterTenant(con, tenant_database);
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

//! CREATE refuses a policy that a request could steer, but a database file can hold one from before it did.
bool CanUse(PolicyRewriteContext &ctx, const string &name, const string &expression) {
	auto parameter = QuackapiPolicyRequestParameter(expression);
	if (!parameter.empty()) {
		ctx.Reject("policy \"" + name + "\" uses " + parameter + ", which a request could set");
	}
	return parameter.empty();
}

//! The policies bound to one table. False when the request has to be refused; `ctx` then says why.
bool FindTablePolicy(PolicyRewriteContext &ctx, const PolicyTableIdentity &identity, QuackapiTablePolicy &policy) {
	// Several bindings can protect one table: with a database per tenant, each tenant's table may carry its own.
	vector<reference<const QuackapiRowAccessBinding>> filters;
	vector<reference<const QuackapiMaskingBinding>> masks;
	for (auto &binding : ctx.rap_bindings) {
		if (ctx.Protects(binding.table_name, identity)) {
			filters.push_back(binding);
		}
	}
	for (auto &binding : ctx.mask_bindings) {
		if (ctx.Protects(binding.table_name, identity)) {
			masks.push_back(binding);
		}
	}
	if (!ctx.error.empty()) {
		return false;
	}
	if (filters.empty() && masks.empty()) {
		return true;
	}
	policy.bound = true;
	if (!ctx.authenticated) {
		ctx.deny_unauthenticated = true;
		return false;
	}
	auto &state = QuackapiState::Get(ctx.db);
	for (auto &entry : filters) {
		auto &binding = entry.get();
		QuackapiRowAccessPolicy rap;
		if (!state.Find(binding.policy_name, rap)) {
			ctx.Reject("row-access policy binding references a missing policy");
			return false;
		}
		if (!CanUse(ctx, rap.name, rap.expression)) {
			return false;
		}
		auto filter = "(" + ReplacePolicyIdentifiers(rap.expression, rap.arg_columns, binding.columns) + ")";
		policy.row_filter += (policy.row_filter.empty() ? "" : " AND ") + filter;
	}
	for (auto &entry : masks) {
		auto &binding = entry.get();
		QuackapiMaskingPolicy mask;
		if (!state.Find(binding.policy_name, mask)) {
			ctx.Reject("masking policy binding references a missing policy");
			return false;
		}
		if (!CanUse(ctx, mask.name, mask.expression)) {
			return false;
		}
		std::pair<string, string> masked(binding.column_name,
		                                 ReplacePolicyIdentifiers(mask.expression, {"val"}, {binding.column_name}));
		if (std::find(policy.masks.begin(), policy.masks.end(), masked) == policy.masks.end()) {
			policy.masks.push_back(std::move(masked));
		}
	}
	return true;
}

//! Table functions that cannot reach a table: they turn their arguments into rows, or list what quackapi keeps in
//! memory. Not here: quackapi_queues(), which counts the rows of a table, and what shows the answers or the SQL of
//! other requests, such as quackapi_recorded() and quackapi_spans().
bool ReadsNoTable(const string &function) {
	static const case_insensitive_set_t functions = {"unnest",
	                                                 "range",
	                                                 "generate_series",
	                                                 "json_each",
	                                                 "json_tree",
	                                                 "quackapi_body",
	                                                 "quackapi_api_key_usage",
	                                                 "quackapi_api_keys",
	                                                 "quackapi_auths",
	                                                 "quackapi_error_handlers",
	                                                 "quackapi_graphql_relations",
	                                                 "quackapi_graphql_routes",
	                                                 "quackapi_graphql_tables",
	                                                 "quackapi_groups",
	                                                 "quackapi_hooks",
	                                                 "quackapi_http_pool",
	                                                 "quackapi_logins",
	                                                 "quackapi_metrics",
	                                                 "quackapi_middlewares",
	                                                 "quackapi_mount_targets",
	                                                 "quackapi_mounts",
	                                                 "quackapi_oauth_clients",
	                                                 "quackapi_oauth_grants",
	                                                 "quackapi_policies",
	                                                 "quackapi_reloads",
	                                                 "quackapi_requests",
	                                                 "quackapi_route_stats",
	                                                 "quackapi_routes",
	                                                 "quackapi_servers",
	                                                 "quackapi_statics",
	                                                 "quackapi_streams",
	                                                 "quackapi_telemetry_status",
	                                                 "quackapi_webhooks"};
	return functions.count(function) > 0;
}

//! Readers of files that FROM '<file>' reads as well. Not read_text() and read_blob(), which take any file.
bool ReadsDataFiles(const string &function) {
	static const case_insensitive_set_t functions = {
	    "read_parquet",       "parquet_scan",      "read_csv",    "read_csv_auto",          "read_json",
	    "read_json_auto",     "read_json_objects", "read_ndjson", "read_json_objects_auto", "read_ndjson_auto",
	    "read_ndjson_objects"};
	return functions.count(function) > 0;
}

//! Whether DuckDB reads `path` as a database file, which holds protected tables without their policies.
bool NamesDatabaseFile(const string &path) {
	return ReplacementScan::CanReplace(path, {"db", "ddb", "duckdb"});
}

//! True for the name of a CSV, Parquet or JSON file that is written in the handler, or a list of them. A name from the
//! request could be any file, and a CSV reader gets text out of a database file too.
bool NamesDataFiles(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::CONSTANT) {
		const auto path = expression.Cast<ConstantExpression>().GetLiteral().ToValue();
		return path.type().id() == LogicalTypeId::VARCHAR && !path.IsNull() && !NamesDatabaseFile(path.ToString()) &&
		       ReplacementScan::CanReplace(path.ToString(), {"parquet", "csv", "tsv", "json", "jsonl", "ndjson"});
	}
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &list = expression.Cast<FunctionExpression>();
	auto &paths = list.GetArguments();
	return list.GetQualifiedName().Path().size() == 1 && list.FunctionName() == "list_value" && !paths.empty() &&
	       std::all_of(paths.begin(), paths.end(),
	                   [](const FunctionArgument &path) { return NamesDataFiles(path.GetExpression()); });
}

//! Whether every policy is on a table of a DuckDB database that is there, so that none is on a table of another
//! database system.
bool ProtectsOnlyDuckDBTables(PolicyRewriteContext &ctx) {
	auto in_duckdb = [&](const string &table_name) {
		QualifiedName name;
		string error;
		if (!QualifiedName::TryParse(table_name, name, error)) {
			return false;
		}
		auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_ENTRY, name);
		return entry && entry->ParentCatalog().IsDuckCatalog();
	};
	return std::all_of(ctx.rap_bindings.begin(), ctx.rap_bindings.end(),
	                   [&](const QuackapiRowAccessBinding &binding) { return in_duckdb(binding.table_name); }) &&
	       std::all_of(ctx.mask_bindings.begin(), ctx.mask_bindings.end(),
	                   [&](const QuackapiMaskingBinding &binding) { return in_duckdb(binding.table_name); });
}

//! Whether a table function in FROM cannot reach a protected table. Any that is not known to be harmless may run SQL
//! or read a table by name.
bool CheckTableFunction(const FunctionExpression &function, PolicyRewriteContext &ctx) {
	auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_FUNCTION_ENTRY, function.GetQualifiedName());
	if (!entry || entry->type != CatalogType::TABLE_FUNCTION_ENTRY || !entry->ParentCatalog().IsSystemCatalog()) {
		ctx.Reject("policy enforcement rejects table macros and table functions that are not built in");
		return false;
	}
	auto &name = entry->name.GetIdentifierName();
	if (ReadsNoTable(name)) {
		return true;
	}
	auto &arguments = function.GetArguments();
	if (ReadsDataFiles(name)) {
		if (arguments.empty() || arguments[0].HasName() || !NamesDataFiles(arguments[0].GetExpression())) {
			ctx.Reject(name + "() needs the names of .parquet, .csv, .tsv or .json files written in the handler "
			                  "while a policy exists");
			return false;
		}
		return true;
	}
	if (StringUtil::CIEquals(name, "quackapi_load")) {
		// What a file does is up to whoever names it.
		if (std::any_of(arguments.begin(), arguments.end(), [](const FunctionArgument &argument) {
			    return argument.GetExpression().HasParameter() || argument.GetExpression().HasSubquery();
		    })) {
			ctx.Reject("quackapi_load() needs its file written in the handler while a policy exists");
			return false;
		}
		return true;
	}
	if (StringUtil::CIEquals(name, "postgres_query") || StringUtil::CIEquals(name, "mysql_query")) {
		auto is_text = [&](idx_t i) {
			return i < arguments.size() && !arguments[i].HasName() &&
			       arguments[i].GetExpression().GetExpressionClass() == ExpressionClass::CONSTANT;
		};
		if (!is_text(0) || !is_text(1)) {
			ctx.Reject(name + "() needs its database and its SQL written in the handler while a policy exists");
			return false;
		}
		if (!ProtectsOnlyDuckDBTables(ctx)) {
			ctx.Reject(name + "() could read a table of another database system that has a policy");
			return false;
		}
		return true;
	}
	ctx.Reject("policy enforcement rejects the table function " + name);
	return false;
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
			string path;
			for (auto &part : name.Path()) {
				path += (path.empty() ? "" : ".") + part.GetIdentifierName();
			}
			if (NamesDatabaseFile(path)) {
				ctx.Reject("policy enforcement rejects reading a database file");
				return false;
			}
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
		// Not CopyProperties: DuckDB only allows it between references of the same type.
		replacement->query_location = ref->query_location;
		replacement->sample = ref->sample ? ref->sample->Copy() : nullptr;
		replacement->external_dependency = ref->external_dependency;
		replacement->column_name_alias = base.column_name_alias;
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
		    table_function.function->GetExpressionClass() != ExpressionClass::FUNCTION) {
			ctx.Reject("policy enforcement rejects a table function over a subquery");
			return false;
		}
		return CheckTableFunction(table_function.function->Cast<FunctionExpression>(), ctx) &&
		       RewritePolicyExpression(*table_function.function, ctx);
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
		return ctx.Protects(table_name, identity);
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
	case QueryNodeType::RECURSIVE_CTE_NODE: {
		auto &recursive = node.Cast<RecursiveCTENode>();
		// Only the right side reads the rows so far. On the left the same name is a table.
		if (!RewritePolicyQueryNode(*recursive.left, ctx)) {
			return false;
		}
		ctx.cte_names.push_back(recursive.ctename.GetIdentifierName());
		return RewritePolicyQueryNode(*recursive.right, ctx) && RewritePolicyExpressions(recursive.key_targets, ctx) &&
		       RewritePolicyModifiers(node, ctx);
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

//! The statement with policies in it, or as it was when it touches no protected table.
string RewritePolicySql(const string &sql, PolicyRewriteContext &ctx) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1) {
		ctx.Reject("policy enforcement supports one statement per handler");
		return sql;
	}
	auto &statement = *parser.statements[0];
	ctx.con.context->RunFunctionInTransaction([&]() {
		if (!RewritePolicyStatement(statement, ctx) && ctx.error.empty() && !ctx.deny_unauthenticated) {
			ctx.Reject("policy enforcement could not inspect the statement");
		}
	});
	if (!ctx.rewritten) {
		return sql;
	}
	auto rewritten_sql = statement.ToString();
	if (statement.type != StatementType::SELECT_STATEMENT && !PrintsFaithfully(statement, rewritten_sql)) {
		ctx.Reject("policy enforcement could not print the rewritten statement");
	}
	return rewritten_sql;
}

//! Parse a handler and put policies into every protected table it reads. A handler that touches none keeps its own
//! text. Callers receive an explicit error when a statement cannot be inspected or writes to a protected table.
bool RewriteHandlerWithPoliciesAst(DatabaseInstance &db, const string &handler_sql, bool authenticated,
                                   bool &deny_unauthenticated, string &policy_error, const string &tenant_database,
                                   bool log_refusal, string &rewritten_sql) {
	deny_unauthenticated = false;
	policy_error.clear();
	auto &state = QuackapiState::Get(db);
	auto rap_bindings = state.Snapshot<QuackapiRowAccessBinding>();
	auto mask_bindings = state.Snapshot<QuackapiMaskingBinding>();
	if (rap_bindings.empty() && mask_bindings.empty()) {
		rewritten_sql = handler_sql;
		return true;
	}
	PolicyRewriteContext ctx(db, rap_bindings, mask_bindings, authenticated, tenant_database);
	try {
		if (!QuackapiScript::Is(handler_sql)) {
			rewritten_sql = RewritePolicySql(handler_sql, ctx);
		} else {
			auto script = QuackapiScript::Parse(handler_sql);
			bool rewritten = false;
			for (auto &step : script.steps) {
				ctx.rewritten = false;
				step.sql = RewritePolicySql(step.sql, ctx);
				rewritten = rewritten || ctx.rewritten;
				if (!step.name.empty()) {
					// Like a common table expression, it holds rows that were already filtered.
					ctx.cte_names.push_back(step.name);
				}
			}
			rewritten_sql = rewritten ? script.ToString() : handler_sql;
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
	if (log_refusal) {
		fprintf(stderr, "quackapi: policy refused a handler: %s: %s\n",
		        policy_error.empty() ? "a protected table needs a login" : policy_error.c_str(), handler_sql.c_str());
	}
	rewritten_sql = handler_sql;
	return true;
}

bool QuackapiGetTableReadPolicy(DatabaseInstance &db, const string &table_name, bool authenticated,
                                const string &tenant_database, QuackapiTablePolicy &policy) {
	auto &state = QuackapiState::Get(db);
	auto rap_bindings = state.Snapshot<QuackapiRowAccessBinding>();
	auto mask_bindings = state.Snapshot<QuackapiMaskingBinding>();
	if (rap_bindings.empty() && mask_bindings.empty()) {
		return true;
	}
	PolicyRewriteContext ctx(db, rap_bindings, mask_bindings, authenticated, tenant_database);
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery("SELECT * FROM " + QuackapiQuoteIdentifier(table_name));
	bool allowed = false;
	ctx.con.context->RunFunctionInTransaction([&]() {
		allowed = RewritePolicyStatement(*parser.statements[0], ctx) && ctx.error.empty() && !ctx.deny_unauthenticated;
		auto entry = LookupAsBinder(*ctx.con.context, CatalogType::TABLE_ENTRY, QualifiedName(Identifier(table_name)));
		if (allowed && entry && entry->type == CatalogType::TABLE_ENTRY) {
			allowed = FindTablePolicy(ctx, PolicyRewriteContext::IdentityOf(*entry), policy);
		}
	});
	return allowed;
}

bool QuackapiGetTableWritePolicy(DatabaseInstance &db, const string &table_name, TriggerEventType event,
                                 bool authenticated, const string &tenant_database, QuackapiTablePolicy &policy) {
	auto &state = QuackapiState::Get(db);
	auto rap_bindings = state.Snapshot<QuackapiRowAccessBinding>();
	auto mask_bindings = state.Snapshot<QuackapiMaskingBinding>();
	if (rap_bindings.empty() && mask_bindings.empty()) {
		return true;
	}
	PolicyRewriteContext ctx(db, rap_bindings, mask_bindings, authenticated, tenant_database);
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

string QuackapiPolicyDenied(bool authenticated) {
	return authenticated ? "This endpoint is not allowed to read or write protected data"
	                     : "Policy denies unauthenticated access";
}

string RewriteHandlerWithPolicies(DatabaseInstance &db, const string &handler_sql, bool authenticated,
                                  bool &deny_unauthenticated, string &policy_error, const string &tenant_database,
                                  bool log_refusal) {
	string parsed_rewrite;
	RewriteHandlerWithPoliciesAst(db, handler_sql, authenticated, deny_unauthenticated, policy_error, tenant_database,
	                              log_refusal, parsed_rewrite);
	if (!deny_unauthenticated && policy_error.empty() && QuackapiRequestDefinitions::CatalogMoved()) {
		// A request keeps the policies it started with, but not the views, and one may read a protected table by now.
		const QuackapiLiveDefinitions live;
		string now;
		RewriteHandlerWithPoliciesAst(db, handler_sql, authenticated, deny_unauthenticated, policy_error,
		                              tenant_database, log_refusal, now);
		if (policy_error.empty() && now != parsed_rewrite) {
			policy_error = "a policy or a view has changed since the request began";
		}
	}
	return parsed_rewrite;
}

namespace {

//! Refuses to give a protected table, a masked column or the database around one a new name. Bindings go by name, so
//! the policy would stay with the old name and every row would be open under the new one. The same goes for a column
//! that a row access policy reads, whose requests would all fail.
void CheckRename(PlannerExtensionInput &input, BoundStatement &statement) {
	if (!statement.plan || statement.plan->type != LogicalOperatorType::LOGICAL_ALTER) {
		return;
	}
	auto &alter = *statement.plan->Cast<LogicalAlter>().info;
	string column;
	if (alter.type == AlterType::ALTER_TABLE) {
		auto &table = alter.Cast<AlterTableInfo>();
		if (table.alter_table_type == AlterTableType::RENAME_COLUMN) {
			column = table.Cast<RenameColumnInfo>().old_name.GetIdentifierName();
		} else if (table.alter_table_type != AlterTableType::RENAME_TABLE) {
			return;
		}
	} else if (alter.type != AlterType::ALTER_DATABASE) {
		return;
	}
	auto &db = *input.context.db;
	auto &state = QuackapiState::Get(db);
	const auto rap_bindings = state.Snapshot<QuackapiRowAccessBinding>();
	const auto mask_bindings = state.Snapshot<QuackapiMaskingBinding>();
	if (rap_bindings.empty() && mask_bindings.empty()) {
		return;
	}
	if (alter.type == AlterType::ALTER_DATABASE) {
		const auto &name = alter.GetQualifiedName().Catalog();
		auto check = [&](const string &table_name) {
			QualifiedName table;
			string error;
			if (QualifiedName::TryParse(table_name, table, error) && table.Path().size() == 3 &&
			    table.Catalog() == name) {
				throw InvalidInputException("Cannot rename database \"%s\": %s has a row access or masking policy, "
				                            "which goes by name and would no longer protect it. Drop the policy from "
				                            "the table first, and bind it again after the rename",
				                            name.GetIdentifierName(), table_name);
			}
		};
		for (auto &binding : rap_bindings) {
			check(binding.table_name);
		}
		for (auto &binding : mask_bindings) {
			check(binding.table_name);
		}
		return;
	}
	const auto &table = alter.GetQualifiedName();
	const auto database = table.Catalog().GetIdentifierName();
	PolicyRewriteContext ctx(db, rap_bindings, mask_bindings, true, QuackapiIsTenantDatabase(database) ? database : "");
	// By name as well: a table of this very transaction is not visible to the connection of `ctx`.
	const auto spelled = PolicyTableName(input.context, table.ToString());
	auto is_bound = [&](const string &table_name) {
		return StringUtil::CIEquals(table_name, spelled) || ctx.Protects(table_name, table);
	};
	string policy;
	ctx.con.context->RunFunctionInTransaction([&]() {
		for (auto &binding : rap_bindings) {
			if (is_bound(binding.table_name) &&
			    (column.empty() || std::any_of(binding.columns.begin(), binding.columns.end(), [&](const string &name) {
				     return SameCatalogIdentifier(name, column);
			     }))) {
				policy = "row access policy " + QuackapiQuoteIdentifier(binding.policy_name);
			}
		}
		for (auto &binding : mask_bindings) {
			if (is_bound(binding.table_name) &&
			    (column.empty() || SameCatalogIdentifier(binding.column_name, column))) {
				policy = "masking policy " + QuackapiQuoteIdentifier(binding.policy_name);
			}
		}
	});
	if (!policy.empty()) {
		throw InvalidInputException("Cannot rename %s: %s goes by its name and would no longer protect it. Drop the "
		                            "policy from the table first, and bind it again after the rename",
		                            column.empty() ? "table " + spelled : "column " + QuackapiQuoteIdentifier(column),
		                            policy);
	}
}

//! The filter of a policy, which BuildSecureSubqueryQuoted marked.
bool IsPolicyFilter(const LogicalOperator &plan) {
	return plan.type == LogicalOperatorType::LOGICAL_FILTER && plan.expressions.size() == 1 &&
	       ExpressionBarrier::IsBarrier(*plan.expressions[0]);
}

//! Computes what reads no column, such as a cast of a request value, so that only what is left can still throw.
void FoldConstants(ClientContext &context, unique_ptr<Expression> &expression) {
	// A lambda has no value of its own: computing one is an internal error, which stops the whole database.
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_LAMBDA ||
	    expression->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return;
	}
	Value value;
	if (expression->IsFoldable() && ExpressionExecutor::TryEvaluateScalar(context, *expression, value)) {
		expression = make_uniq<BoundConstantExpression>(std::move(value));
		return;
	}
	ExpressionIterator::EnumerateChildren(*expression,
	                                      [&](unique_ptr<Expression> &child) { FoldConstants(context, child); });
}

//! DuckDB may run the conditions of a handler before the filter of a policy, and an error in one of them quotes the
//! value that it failed on. stats() shows the smallest and largest value of a column whatever the filter is, and is
//! volatile, as is what could tell on which rows it ran. `may_move`: a condition further up may take over what is
//! computed here.
bool CanReveal(ClientContext &context, LogicalOperator &plan, bool may_move) {
	if (IsPolicyFilter(plan)) {
		return false;
	}
	may_move = may_move || plan.type == LogicalOperatorType::LOGICAL_FILTER || plan.children.size() > 1;
	bool result = false;
	LogicalOperatorVisitor::EnumerateExpressions(plan, [&](unique_ptr<Expression> *expression) {
		auto copy = (*expression)->Copy();
		FoldConstants(context, copy);
		result = result || copy->IsVolatile() || (may_move && copy->CanThrow());
	});
	for (auto &child : plan.children) {
		result = result || CanReveal(context, *child, may_move);
	}
	return result;
}

//! Makes a secure view of each protected table: what can throw then only sees the rows that passed the filter, and
//! everything else is still pushed down to the scan. Without `secure`, only takes the marks off, because a view also
//! keeps ORDER BY ... LIMIT and joins from skipping parts of the table. True when `plan` has the filter of a table
//! whose projection is still to come, which is further up when a mask has a subquery.
bool SecureTables(unique_ptr<LogicalOperator> &plan, bool secure) {
	bool filtered = false;
	for (auto &child : plan->children) {
		filtered = SecureTables(child, secure) || filtered;
	}
	if (IsPolicyFilter(*plan)) {
		auto &conditions = plan->expressions;
		auto condition = std::move(conditions[0]->Cast<BoundFunctionExpression>().GetChildrenMutable()[0]);
		conditions[0] = std::move(condition);
		LogicalFilter::SplitPredicates(conditions);
		return true;
	}
	if (!filtered || plan->type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return filtered;
	}
	if (secure) {
		plan = make_uniq<LogicalSecureView>("policy", std::move(plan));
	}
	return false;
}

bool HasPolicyFilter(const LogicalOperator &plan) {
	if (IsPolicyFilter(plan)) {
		return true;
	}
	for (auto &child : plan.children) {
		if (HasPolicyFilter(*child)) {
			return true;
		}
	}
	return false;
}

void SecurePolicies(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	// WHY: CanReveal copies every expression of the plan and computes its constants, and this runs for every
	// statement of the database. A request that binds a 1 MB upload paid for two more copies of the file, 8% of
	// its time, on a server with no policy at all. Without a policy's filter there is nothing to secure.
	if (!HasPolicyFilter(*plan)) {
		return;
	}
	SecureTables(plan, CanReveal(input.context, *plan, false));
}

void FindMysqlScans(LogicalOperator &plan, vector<reference<LogicalGet>> &scans) {
	if (plan.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = plan.Cast<LogicalGet>();
		auto table = get.GetTable();
		if (table && table->ParentCatalog().GetCatalogType() == "mysql") {
			scans.push_back(get);
		}
	}
	for (auto &child : plan.children) {
		FindMysqlScans(*child, scans);
	}
}

bool IsText(const LogicalType &type) {
	return TypeVisitor::Contains(type, LogicalTypeId::VARCHAR);
}

//! Whether DuckDB can turn part of `expression` into a constant text that has a backslash, or that only it can compute.
bool MayGiveBackslash(const Expression &expression) {
	reference<const Expression> inner(expression);
	while (BoundCastExpression::IsCast(inner)) {
		inner = BoundCastExpression::Child(inner.get().Cast<BoundFunctionExpression>());
	}
	if (inner.get().GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return StringUtil::Contains(inner.get().Cast<BoundConstantExpression>().GetValue().ToString(), "\\");
	}
	if (inner.get().GetExpressionClass() == ExpressionClass::BOUND_PARAMETER) {
		auto &data = inner.get().Cast<BoundParameterExpression>().ParameterData();
		return !data || StringUtil::Contains(data->GetValue().ToString(), "\\");
	}
	if (IsText(expression.GetReturnType()) && expression.IsFoldable()) {
		return true;
	}
	bool result = false;
	ExpressionIterator::EnumerateChildren(inner.get(),
	                                      [&](const Expression &child) { result = result || MayGiveBackslash(child); });
	return result;
}

//! Collects the tables whose text `expression` reads.
void FindText(const Expression &expression, unordered_set<idx_t> &tables) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF && IsText(expression.GetReturnType())) {
		tables.insert(expression.Cast<BoundColumnRefExpression>().Binding().table_index.index);
	}
	ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) { FindText(child, tables); });
}

//! Whether a filter that DuckDB derives from `plan` may compare a column with a text that has a backslash. The text is
//! a constant of the plan, or, once the query runs, one that another part of it has read.
bool MayFilterOnBackslash(const LogicalOperator &plan, bool one_scan) {
	bool combines_rows = false;
	switch (plan.type) {
	case LogicalOperatorType::LOGICAL_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
		combines_rows = true;
		break;
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
		return true;
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		// Limits a later scan to the values that an earlier one has found.
		combines_rows = !one_scan;
		break;
	default:
		break;
	}
	bool result = false;
	LogicalOperatorVisitor::EnumerateExpressions(plan, [&](const unique_ptr<Expression> *expression) {
		unordered_set<idx_t> tables;
		FindText(**expression, tables);
		result = result || tables.size() > (combines_rows ? 0 : 1) || MayGiveBackslash(**expression);
	});
	for (auto &child : plan.children) {
		result = result || MayFilterOnBackslash(*child, one_scan);
	}
	return result;
}

//! DuckDB's MySQL extension writes the filters of a scan into its SQL and doubles the quotes in a text, but not the
//! backslashes. For MySQL a backslash and a quote are one escaped quote, so the text would end early and the rest of
//! it would run as SQL. DuckDB applies such a filter itself, after the scan.
void KeepBackslashesFromMysql(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	vector<reference<LogicalGet>> scans;
	FindMysqlScans(*plan, scans);
	if (scans.empty() || !MayFilterOnBackslash(*plan, scans.size() == 1)) {
		return;
	}
	for (auto &scan : scans) {
		scan.get().function.filter_pushdown = false;
	}
}

} // namespace

void RegisterQuackapiPolicyGuard(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto &config = DBConfig::GetConfig(db);
	PlannerExtension extension;
	extension.post_bind_function = CheckRename;
	PlannerExtension::Register(config, std::move(extension));
	OptimizerExtension optimizer;
	optimizer.pre_optimize_function = SecurePolicies;
	OptimizerExtension::Register(config, std::move(optimizer));
	OptimizerExtension mysql;
	mysql.pre_optimize_function = KeepBackslashesFromMysql;
	OptimizerExtension::Register(config, std::move(mysql));
	// LIKE ... ESCAPE fails on a pattern that ends in the escape character, but only once a row matches all before it.
	// DuckDB does not say that these can throw, so it ran them on hidden rows, and a caller could spell those out.
	for (auto name : {"like_escape", "not_like_escape", "ilike_escape", "not_ilike_escape"}) {
		loader.GetFunction(name).functions.SetFallible();
	}
}

ParserExtension PolicyDdlParserExtension() {
	return QuackapiStatement<PolicyStatement>::Extension<PolicyDdlParse>();
}

TableFunction GetQuackapiPoliciesFunction() {
	return QuackapiListing<PolicyEntry>::Function("quackapi_policies", {},
	                                              {{"name", LogicalType::VARCHAR},
	                                               {"kind", LogicalType::VARCHAR},
	                                               {"signature", LogicalType::VARCHAR},
	                                               {"expression", LogicalType::VARCHAR},
	                                               {"bound_table", LogicalType::VARCHAR},
	                                               {"bound_columns", LogicalType::VARCHAR}},
	                                              SnapshotPolicyEntries, [](const PolicyEntry &e) -> vector<Value> {
		                                              return {Value(e.name),        Value(e.kind),
		                                                      Value(e.signature),   Value(e.expression),
		                                                      Value(e.bound_table), Value(e.bound_columns)};
	                                              });
}

} // namespace duckdb
