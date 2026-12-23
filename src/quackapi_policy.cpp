#include "quackapi_policy.hpp"

#include <algorithm>

#include "duckdb/catalog/catalog.hpp"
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
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/list.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

bool IsIdentStart(char c) {
	return StringUtil::CharacterIsAlpha(c) || c == '_';
}

bool IsIdentChar(char c) {
	return StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) || c == '_';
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
			typ = QuackapiCanonicalTypeName(StringUtil::Upper(s.substr(ts, i - ts)));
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
	auto where_sql = where_expr_or_empty.empty() ? string() : " WHERE (" + where_expr_or_empty + ")";
	if (masked_cols.empty()) {
		return "SELECT * FROM " + physical_relation + where_sql;
	}
	vector<string> excludes;
	vector<string> extras;
	for (auto &masked : masked_cols) {
		auto column = QuackapiQuoteIdentifier(masked.first);
		excludes.push_back(column);
		extras.push_back("(" + masked.second + ") AS " + column);
	}
	return "SELECT * EXCLUDE (" + QuackapiJoinNames(excludes) + "), " + QuackapiJoinNames(extras) + " FROM " +
	       physical_relation + where_sql;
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
	statement.name = QuackapiConsumeToken(rest);
	if (rest.empty()) {
		return "CREATE ROW ACCESS POLICY <name> AS (<cols>) RETURNS BOOLEAN USING (<expr>)";
	}
	string columns;
	if (!QuackapiConsumeKeyword(rest, "AS") || !QuackapiConsumeParens(rest, columns)) {
		return "Expected AS (<cols>) after policy name";
	}
	string error;
	if (!ParseColList(columns, statement.arg_columns, statement.arg_types, error)) {
		return "ROW ACCESS POLICY AS (...): " + error;
	}
	if (!QuackapiConsumeKeyword(rest, "RETURNS")) {
		return "Expected RETURNS BOOLEAN after AS (...)";
	}
	if (!QuackapiConsumeKeyword(rest, "BOOLEAN")) {
		return "ROW ACCESS POLICY must RETURNS BOOLEAN";
	}
	return ParseUsing(rest, "RETURNS BOOLEAN", statement.expression);
}

//! <name> ON <type> USING (<expr>)
string ParseCreateMaskingPolicy(string &rest, PolicyStatement &statement) {
	statement.name = QuackapiConsumeToken(rest);
	if (rest.empty()) {
		return "CREATE MASKING POLICY <name> ON <type> USING (<expr>)";
	}
	if (!QuackapiConsumeKeyword(rest, "ON")) {
		return "Expected ON <type> after masking policy name";
	}
	statement.value_type = QuackapiCanonicalTypeName(StringUtil::Upper(QuackapiConsumeToken(rest)));
	if (rest.empty()) {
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
	statement.table_name = table.ToString();
	if (QuackapiConsumePrefix(rest, "DROP ROW ACCESS POLICY")) {
		if (!QuackapiIsSingleName(rest)) {
			return ParserExtensionParseResult("ALTER TABLE … DROP ROW ACCESS POLICY expects a policy name");
		}
		statement.action = PolicyAction::UNBIND_ROW;
		statement.name = rest;
		return PolicyParsed(std::move(statement));
	}
	if (QuackapiConsumePrefix(rest, "MODIFY COLUMN") || QuackapiConsumePrefix(rest, "ALTER COLUMN")) {
		if (rest[0] == '"') {
			return ParserExtensionParseResult("Quoted column names in SET MASKING POLICY not yet supported");
		}
		statement.column_name = QuackapiConsumeToken(rest);
		if (!std::all_of(statement.column_name.begin(), statement.column_name.end(), IsIdentChar)) {
			return ParserExtensionParseResult();
		}
		if (QuackapiConsumePrefix(rest, "SET MASKING POLICY")) {
			if (!QuackapiIsSingleName(rest)) {
				return ParserExtensionParseResult("SET MASKING POLICY expects a policy name");
			}
			statement.action = PolicyAction::BIND_MASK;
			statement.or_replace = true; // SET replaces
			statement.name = rest;
			return PolicyParsed(std::move(statement));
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
	statement.name = QuackapiConsumeToken(rest);
	string columns;
	if (!QuackapiConsumeKeyword(rest, "ON") || !QuackapiConsumeParens(rest, columns)) {
		return ParserExtensionParseResult("Expected ON (<cols>) after policy name");
	}
	string error;
	if (!ParseColList(columns, statement.arg_columns, statement.arg_types, error)) {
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
		statement.name = rest;
		error = QuackapiIsSingleName(rest) ? string() : "DROP ROW ACCESS POLICY expects a single policy name";
	} else if (QuackapiConsumePrefix(rest, "DROP MASKING POLICY")) {
		statement.action = PolicyAction::DROP_MASK;
		statement.name = rest;
		error = QuackapiIsSingleName(rest) ? string() : "DROP MASKING POLICY expects a single policy name";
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

string PolicyStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	switch (action) {
	case Action::CREATE_ROW:
		state.AddRowAccessPolicy({name, arg_columns, arg_types, expression}, or_replace);
		return StringUtil::Format("Row access policy %s", name);
	case Action::CREATE_MASK:
		state.AddMaskingPolicy({name, value_type, expression}, or_replace);
		return StringUtil::Format("Masking policy %s ON %s", name, value_type);
	case Action::DROP_ROW:
		if (!state.DropRowAccessPolicy(name)) {
			throw InvalidInputException("Row access policy \"%s\" does not exist", name);
		}
		return StringUtil::Format("Dropped row access policy %s", name);
	case Action::DROP_MASK:
		if (!state.DropMaskingPolicy(name)) {
			throw InvalidInputException("Masking policy \"%s\" does not exist", name);
		}
		return StringUtil::Format("Dropped masking policy %s", name);
	case Action::BIND_ROW:
		state.BindRowAccessPolicy({table_name, name, arg_columns}, or_replace);
		return StringUtil::Format("Bound row access policy %s on %s", name, table_name);
	case Action::UNBIND_ROW:
		if (!state.UnbindRowAccessPolicy(table_name, name)) {
			throw InvalidInputException("Table \"%s\" has no row access policy \"%s\"", table_name, name);
		}
		return StringUtil::Format("Dropped row access policy %s from %s", name, table_name);
	case Action::BIND_MASK:
		state.BindMaskingPolicy({table_name, column_name, name}, or_replace);
		return StringUtil::Format("Set masking policy %s on %s.%s", name, table_name, column_name);
	case Action::UNBIND_MASK:
		if (!state.UnbindMaskingPolicy(table_name, column_name)) {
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
	auto row_bindings = state.SnapshotRowAccessBindings();
	for (auto &policy : state.SnapshotRowAccessPolicies()) {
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
	auto mask_bindings = state.SnapshotMaskingBindings();
	for (auto &policy : state.SnapshotMaskingPolicies()) {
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

//! Parsed identity of a catalog relation. Policy DDL historically stores a
//! string name, so turn that name into the same AST representation used for a
//! route before comparing it to a route reference.
struct PolicyTableIdentity {
	string catalog;
	string schema;
	string table;
};

bool SameCatalogIdentifier(const string &left, const string &right) {
	return StringUtil::Lower(left) == StringUtil::Lower(right);
}

PolicyTableIdentity IdentityFromName(const QualifiedName &name, const string &default_catalog) {
	PolicyTableIdentity identity;
	identity.catalog = name.Catalog().empty() ? default_catalog : name.Catalog().GetIdentifierName();
	identity.schema = name.Schema().empty() ? "main" : name.Schema().GetIdentifierName();
	identity.table = name.Name().GetIdentifierName();
	return identity;
}

bool ParsePolicyTableIdentity(const string &table_name, const string &default_catalog, PolicyTableIdentity &identity) {
	QualifiedName name;
	string error;
	if (!QualifiedName::TryParse(table_name, name, error)) {
		return false;
	}
	identity = IdentityFromName(name, default_catalog);
	return !identity.table.empty();
}

bool SamePolicyTableIdentity(const PolicyTableIdentity &left, const PolicyTableIdentity &right) {
	return SameCatalogIdentifier(left.catalog, right.catalog) && SameCatalogIdentifier(left.schema, right.schema) &&
	       SameCatalogIdentifier(left.table, right.table);
}

string QuotePolicyTableIdentity(const PolicyTableIdentity &identity) {
	return QuackapiQuoteIdentifier(identity.catalog) + "." + QuackapiQuoteIdentifier(identity.schema) + "." +
	       QuackapiQuoteIdentifier(identity.table);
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
				if (SameCatalogIdentifier(token, from[j])) {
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

struct PolicyRewriteContext {
	DatabaseInstance &db;
	Connection con;
	const vector<QuackapiRowAccessBinding> &rap_bindings;
	const vector<QuackapiMaskingBinding> &mask_bindings;
	bool authenticated;
	string default_catalog;
	bool deny_unauthenticated = false;
	string error;
	unordered_map<string, bool> view_cache;
	unordered_map<string, bool> macro_cache;
	vector<string> cte_names;
	unordered_map<string, PolicyTableIdentity> binding_identities;

	const PolicyTableIdentity *BindingIdentity(const string &table_name) {
		auto found = binding_identities.find(table_name);
		if (found != binding_identities.end()) {
			return &found->second;
		}
		PolicyTableIdentity identity;
		if (!ParsePolicyTableIdentity(table_name, default_catalog, identity)) {
			Reject("policy binding has an invalid catalog identity");
			return nullptr;
		}
		return &binding_identities.emplace(table_name, std::move(identity)).first->second;
	}

	PolicyRewriteContext(DatabaseInstance &db_p, const vector<QuackapiRowAccessBinding> &rap_bindings_p,
	                     const vector<QuackapiMaskingBinding> &mask_bindings_p, bool authenticated_p)
	    : db(db_p), con(db_p), rap_bindings(rap_bindings_p), mask_bindings(mask_bindings_p),
	      authenticated(authenticated_p),
	      default_catalog(DatabaseManager::GetDefaultDatabase(*con.context).GetIdentifierName()) {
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

bool IsCatalogView(PolicyRewriteContext &ctx, const PolicyTableIdentity &identity, bool &is_view) {
	auto key = StringUtil::Lower(identity.catalog) + "\x1f" + StringUtil::Lower(identity.schema) + "\x1f" +
	           StringUtil::Lower(identity.table);
	auto cached = ctx.view_cache.find(key);
	if (cached != ctx.view_cache.end()) {
		is_view = cached->second;
		return true;
	}
	try {
		auto entry =
		    Catalog::GetEntry(*ctx.con.context,
		                      EntryLookupInfo(CatalogType::TABLE_ENTRY,
		                                      QualifiedName(Identifier(identity.catalog), Identifier(identity.schema),
		                                                    Identifier(identity.table))),
		                      OnEntryNotFound::RETURN_NULL);
		is_view = entry && entry->type == CatalogType::VIEW_ENTRY;
	} catch (...) {
		return false;
	}
	ctx.view_cache.emplace(std::move(key), is_view);
	return true;
}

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

//! Policy-bearing relations can occur in scalar/EXISTS/IN subqueries inside a
//! SELECT list, predicate, join condition, or modifier — not only in FROM.
//! Walk parsed expressions recursively so those reads receive the same AST
//! rewrite as top-level relation sources.
bool RewritePolicyExpression(ParsedExpression &expression, PolicyRewriteContext &ctx) {
	if (!ctx.error.empty()) {
		return false;
	}
	try {
		if (expression.GetExpressionClass() == ExpressionClass::FUNCTION) {
			auto &function = expression.Cast<FunctionExpression>();
			auto name = function.GetQualifiedName().ToString();
			auto cached = ctx.macro_cache.find(name);
			bool is_macro;
			if (cached == ctx.macro_cache.end()) {
				auto entry = Catalog::GetEntry(
				    *ctx.con.context, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedName()),
				    OnEntryNotFound::RETURN_NULL);
				is_macro = entry && entry->type == CatalogType::MACRO_ENTRY;
				ctx.macro_cache.emplace(name, is_macro);
			} else {
				is_macro = cached->second;
			}
			if (is_macro) {
				ctx.Reject("policy enforcement rejects scalar macro dependencies");
				return false;
			}
		}
		if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			auto &subquery = expression.Cast<SubqueryExpression>();
			if (!subquery.Subquery() || !RewritePolicySelect(*subquery.SubqueryMutable(), ctx)) {
				if (ctx.error.empty()) {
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
		auto identity = IdentityFromName(base.GetQualifiedName(), ctx.default_catalog);
		bool is_view = false;
		if (!IsCatalogView(ctx, identity, is_view)) {
			ctx.Reject("policy enforcement could not resolve catalog object identity");
			return false;
		}
		if (is_view) {
			// A view can hide a protected relation. Do not infer dependencies from
			// view SQL text: reject the indirect source until it has a bound rewrite.
			ctx.Reject("policy enforcement rejects indirect view reads");
			return false;
		}

		const QuackapiRowAccessBinding *rap_binding = nullptr;
		const QuackapiMaskingBinding *first_mask = nullptr;
		for (auto &binding : ctx.rap_bindings) {
			auto bound = ctx.BindingIdentity(binding.table_name);
			if (!bound) {
				return false;
			}
			if (SamePolicyTableIdentity(identity, *bound)) {
				rap_binding = &binding;
				break;
			}
		}
		for (auto &binding : ctx.mask_bindings) {
			auto bound = ctx.BindingIdentity(binding.table_name);
			if (!bound) {
				return false;
			}
			if (SamePolicyTableIdentity(identity, *bound)) {
				first_mask = &binding;
				break;
			}
		}
		if (!rap_binding && !first_mask) {
			return true;
		}
		if (!ctx.authenticated) {
			ctx.deny_unauthenticated = true;
			return false;
		}

		auto &state = QuackapiState::Get(ctx.db);
		QuackapiRowAccessPolicy rap;
		string where_expr;
		if (rap_binding) {
			if (!state.GetRowAccessPolicy(rap_binding->policy_name, rap)) {
				ctx.Reject("row-access policy binding references a missing policy");
				return false;
			}
			where_expr = ReplacePolicyIdentifiers(rap.expression, rap.arg_columns, rap_binding->columns);
		}

		vector<std::pair<string, string>> masked;
		for (auto &binding : ctx.mask_bindings) {
			auto bound = ctx.BindingIdentity(binding.table_name);
			if (!bound) {
				return false;
			}
			if (!SamePolicyTableIdentity(identity, *bound)) {
				continue;
			}
			QuackapiMaskingPolicy mask;
			if (!state.GetMaskingPolicy(binding.policy_name, mask)) {
				ctx.Reject("masking policy binding references a missing policy");
				return false;
			}
			masked.emplace_back(
			    binding.column_name,
			    SubstituteValPlaceholder(mask.expression, QuackapiQuoteIdentifier(binding.column_name)));
		}

		unique_ptr<SelectStatement> secure_query;
		if (!ParseSecureSubquery(BuildSecureSubqueryQuoted(QuotePolicyTableIdentity(identity), where_expr, masked),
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
		return true;
	}
	case TableReferenceType::TABLE_FUNCTION:
		ctx.Reject("policy enforcement rejects table functions and table macros");
		return false;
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
			ctx.Reject("policy enforcement could not inspect a common table expression");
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
	default:
		ctx.Reject("policy enforcement rejects an unsupported query form");
		return false;
	}
}

//! Parse and rewrite every supported SELECT shape. Callers receive an explicit
//! error when a protected relation cannot be inspected safely.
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
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
			ctx.Reject("policy enforcement supports one SELECT statement per handler");
		} else {
			auto &select = parser.statements[0]->Cast<SelectStatement>();
			ctx.con.context->RunFunctionInTransaction([&]() { RewritePolicySelect(select, ctx); });
			if (ctx.error.empty() && !ctx.deny_unauthenticated) {
				rewritten_sql = select.ToString();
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
	rewritten_sql = handler_sql;
	return true;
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
