#include "quackapi_script.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

#include <algorithm>

namespace duckdb {

namespace {

//! Length of the opening `$$` or `$tag$`, or 0.
idx_t DollarQuote(const string &text) {
	if (text.empty() || text[0] != '$') {
		return 0;
	}
	idx_t end = 1;
	while (end < text.size() && (StringUtil::CharacterIsAlphaNumeric(text[end]) || text[end] == '_')) {
		end++;
	}
	return end < text.size() && text[end] == '$' ? end + 1 : 0;
}

bool CanBeStep(StatementType type) {
	return type == StatementType::SELECT_STATEMENT || type == StatementType::INSERT_STATEMENT ||
	       type == StatementType::UPDATE_STATEMENT || type == StatementType::DELETE_STATEMENT ||
	       type == StatementType::MERGE_INTO_STATEMENT;
}

//! Statements split at the semicolons outside quotes and comments. The comments are dropped.
vector<string> SplitStatements(const string &text) {
	vector<string> result;
	string current;
	auto tokens = Parser::Tokenize(text);
	for (idx_t i = 0; i < tokens.size(); i++) {
		if (tokens[i].type == SimplifiedTokenType::SIMPLIFIED_TOKEN_COMMENT) {
			current += " ";
			continue;
		}
		const idx_t end = i + 1 < tokens.size() ? idx_t(tokens[i + 1].start) : text.size();
		auto token = text.substr(tokens[i].start, end - tokens[i].start);
		if (token[0] == ';') {
			result.push_back(QuackapiTrim(current));
			current.clear();
			token = token.substr(1);
		}
		current += token;
	}
	result.push_back(QuackapiTrim(current));
	return result;
}

void Check(QueryResult &result) {
	if (result.HasError()) {
		result.ThrowError();
	}
}

//! A table column cannot hold a TYPE, which the answers of quackapi_get() and quackapi_selfdispatch() have inside. It
//! is kept as the type's name; the appender casts.
LogicalType LetColumnType(const LogicalType &type) {
	// A bare parameter has no type while planning; as in every other place, it is then text.
	const auto becomes_text = [](const LogicalType &part) {
		return part.id() == LogicalTypeId::UNKNOWN || part.id() == LogicalTypeId::TYPE;
	};
	if (!TypeVisitor::Contains(type, becomes_text)) {
		return type;
	}
	return TypeVisitor::VisitReplace(
	    type, [&](const LogicalType &part) { return becomes_text(part) ? LogicalType(LogicalType::VARCHAR) : part; });
}

void CreateLetTable(Connection &con, const string &name, const vector<string> &names,
                    const vector<LogicalType> &types) {
	string columns;
	for (idx_t i = 0; i < names.size(); i++) {
		columns += (i == 0 ? "" : ", ") + QuackapiQuoteIdentifier(names[i]) + " " + LetColumnType(types[i]).ToString();
	}
	Check(*con.Query("CREATE TEMP TABLE " + QuackapiQuoteIdentifier(name) + " (" + columns + ")"));
}

unique_ptr<PreparedStatement> PrepareStep(Connection &con, const string &sql) {
	auto prepared = con.Prepare(sql);
	if (prepared->HasError()) {
		prepared->GetErrorObject().Throw();
	}
	return prepared;
}

//! The statement for asking which columns it returns: DuckDB does not say while a parameter has no value. One of no
//! declared type arrives as text.
unique_ptr<PreparedStatement> PrepareForColumns(Connection &con, const string &sql) {
	return PrepareStep(con,
	                   QuackapiReplaceParameters(sql, [](const string &) { return string("CAST(NULL AS VARCHAR)"); }));
}

//! Rolls back unless Commit() was reached. In a transaction that the caller opened, which it also ends, only the tables
//! of the LETs are dropped again.
struct ScriptTransaction {
	explicit ScriptTransaction(Connection &con_p) : con(con_p), joined(con_p.HasActiveTransaction()) {
		if (!joined) {
			con.BeginTransaction();
		}
	}
	~ScriptTransaction() {
		if (joined) {
			for (auto &name : let_tables) {
				// Fails when a statement has spoiled the transaction, and then the tables go with it.
				con.Query("DROP TABLE temp.main." + QuackapiQuoteIdentifier(name));
			}
		} else if (!done) {
			try {
				con.Rollback();
			} catch (...) { // NOLINT: a failed statement may already have ended it
			}
		}
	}
	void Commit() {
		done = true;
		if (!joined) {
			con.Commit();
		}
	}
	Connection &con;
	const bool joined;
	bool done = false;
	vector<string> let_tables;
};

} // namespace

bool QuackapiScript::Is(const string &handler_sql) {
	return DollarQuote(QuackapiTrim(handler_sql)) > 0;
}

bool QuackapiChangesData(const SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
		return true;
	case StatementType::SELECT_STATEMENT:
		break;
	default:
		return false;
	}
	// DuckDB takes a write only in the outermost WITH, never in a subquery, a view or a macro.
	for (auto &entry : statement.Cast<SelectStatement>().node->cte_map.map) {
		switch (entry.second->query_node->type) {
		case QueryNodeType::INSERT_QUERY_NODE:
		case QueryNodeType::UPDATE_QUERY_NODE:
		case QueryNodeType::DELETE_QUERY_NODE:
		case QueryNodeType::MERGE_QUERY_NODE:
			return true;
		default:
			break;
		}
	}
	return false;
}

bool QuackapiChangesData(const string &handler_sql) {
	try {
		if (QuackapiScript::Is(handler_sql)) {
			return QuackapiScript::Parse(handler_sql).changes_data;
		}
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(handler_sql);
		for (auto &statement : parser.statements) {
			if (QuackapiChangesData(*statement)) {
				return true;
			}
		}
	} catch (std::exception &) {
	}
	return false;
}

QuackapiScript QuackapiScript::Parse(const string &handler_sql) {
	auto text = QuackapiTrim(handler_sql);
	const auto quote = DollarQuote(text);
	if (quote == 0 || text.size() < 2 * quote || text.compare(text.size() - quote, quote, text.substr(0, quote)) != 0 ||
	    text.find(text.substr(0, quote), quote) != text.size() - quote) {
		throw InvalidInputException("Expected nothing after the closing $$ of the handler");
	}
	QuackapiScript script;
	for (auto &statement : SplitStatements(text.substr(quote, text.size() - 2 * quote))) {
		if (statement.empty()) {
			continue;
		}
		Step step;
		step.sql = statement;
		if (QuackapiConsumeKeyword(step.sql, "LET")) {
			if (!QuackapiConsumeIdentifier(step.sql, step.name) || !QuackapiConsumeKeyword(step.sql, "AS")) {
				throw InvalidInputException("Expected LET <name> AS <statement>");
			}
		}
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(step.sql);
		if (parser.statements.size() != 1 || !CanBeStep(parser.statements[0]->type)) {
			throw InvalidInputException(
			    "A handler of several statements takes SELECT, INSERT, UPDATE, DELETE and MERGE "
			    "INTO. For a table that lasts as long as the request, use LET <name> AS "
			    "<statement>. Not possible here: %s",
			    step.sql);
		}
		script.changes_data = script.changes_data || QuackapiChangesData(*parser.statements[0]);
		script.steps.push_back(std::move(step));
	}
	if (script.steps.empty()) {
		throw InvalidInputException("There is no statement between the dollar quotes");
	}
	if (!script.steps.back().name.empty()) {
		throw InvalidInputException("The last statement is the answer, so it cannot be a LET");
	}
	return script;
}

vector<QuackapiParamSpec> QuackapiDeclaredParams(Connection &con, const QuackapiRoute &route) {
	auto params = route.params;
	if (route.body_blob || !route.body_type.empty()) {
		QuackapiParamSpec body;
		body.name = "body";
		body.type_name = route.body_blob ? "BLOB" : QuackapiBodySqlType(con, route.body_type);
		params.push_back(std::move(body));
		con.context->RunFunctionInTransaction([&]() { QuackapiResolveParams(*con.context, params); });
		// The fields of an object are parameters too, with the types that BODY TYPE gives them.
		const auto body_type = params.back().type;
		if (body_type.id() == LogicalTypeId::STRUCT) {
			for (auto &child : StructType::GetChildTypes(body_type)) {
				QuackapiParamSpec field;
				field.name = child.first.GetIdentifierName();
				field.type_name = child.second.ToString();
				field.type = child.second;
				auto declared = [&](const QuackapiParamSpec &param) {
					return StringUtil::CIEquals(param.name, field.name) && !param.type_name.empty();
				};
				if (std::none_of(params.begin(), params.end(), declared)) {
					params.push_back(std::move(field));
				}
			}
		}
	}
	return params;
}

string QuackapiScript::Body(const string &handler_sql) {
	auto text = QuackapiTrim(handler_sql);
	const auto quote = DollarQuote(text);
	return text.substr(quote, text.size() - 2 * quote);
}

string QuackapiScript::ToString() const {
	string body;
	for (auto &step : steps) {
		body += (step.name.empty() ? "" : "LET " + QuackapiQuoteIdentifier(step.name) + " AS ") + step.sql + ";\n";
	}
	// The statements may hold dollar quotes of their own.
	string quote = "$$";
	for (idx_t i = 0; body.find(quote) != string::npos; i++) {
		quote = "$q" + std::to_string(i) + "$";
	}
	return quote + body + quote;
}

void QuackapiVisitScript(Connection &con, const QuackapiScript &script, const vector<QuackapiParamSpec> &params,
                         const std::function<void(const QuackapiScript::Step &, const string &)> &visit) {
	ScriptTransaction transaction(con);
	for (auto &step : script.steps) {
		// A declared type is known here only from the declaration.
		auto typed = QuackapiReplaceParameters(step.sql, [&](const string &name) {
			for (auto &param : params) {
				if (StringUtil::CIEquals(param.name, name)) {
					auto type = QuackapiParamType(&param, LogicalType::UNKNOWN);
					if (type.id() != LogicalTypeId::UNKNOWN) {
						return "(CAST($" + name + " AS " + type.ToString() + "))";
					}
				}
			}
			return "$" + name;
		});
		visit(step, typed);
		if (step.name.empty()) {
			continue;
		}
		if (con.TableInfo(Identifier(step.name))) {
			throw InvalidInputException("LET %s: there is a table with that name already", step.name);
		}
		auto prepared = PrepareForColumns(con, typed);
		CreateLetTable(con, step.name, QuackapiNames(prepared->GetNames()), prepared->GetTypes());
		transaction.let_tables.push_back(step.name);
	}
}

QuackapiScriptDescription QuackapiDescribeScript(Connection &con, const QuackapiScript &script,
                                                 const vector<QuackapiParamSpec> &params) {
	QuackapiScriptDescription result;
	QuackapiVisitScript(con, script, params, [&](const QuackapiScript::Step &step, const string &sql) {
		auto prepared = PrepareStep(con, sql);
		if (&step == &script.steps.back()) {
			auto columns = prepared->GetNamedParameterMap().empty() ? nullptr : PrepareForColumns(con, sql);
			auto &answer = columns ? *columns : *prepared;
			result.names = QuackapiNames(answer.GetNames());
			result.types = answer.GetTypes();
		}
		for (auto &entry : prepared->GetNamedParameterMap()) {
			result.named_parameters.emplace(entry.first, result.named_parameters.size() + 1);
		}
		for (auto &entry : prepared->GetExpectedParameterTypes()) {
			auto &known = result.expected_types.emplace(entry.first, entry.second).first->second;
			if (known.id() == LogicalTypeId::UNKNOWN) {
				known = entry.second;
			}
		}
		auto &properties = prepared->GetStatementProperties();
		for (auto &entry : properties.read_databases) {
			result.versioned = result.versioned && entry.second.catalog_version.IsValid();
		}
		for (auto &entry : properties.modified_databases) {
			result.versioned = result.versioned && entry.second.identity.catalog_version.IsValid();
		}
	});
	return result;
}

unique_ptr<QueryResult> QuackapiRunScript(Connection &con, const QuackapiScript &script,
                                          const identifier_map_t<BoundParameterData> &values) {
	try {
		ScriptTransaction transaction(con);
		unique_ptr<QueryResult> result;
		for (auto &step : script.steps) {
			auto statements = con.ExtractStatements(step.sql);
			if (statements.size() != 1) {
				throw InternalException("a step of a handler is one statement");
			}
			identifier_map_t<BoundParameterData> used;
			for (auto &entry : statements[0]->named_param_map) {
				auto value = values.find(entry.first);
				if (value != values.end()) {
					used[entry.first] = value->second;
				}
			}
			QueryParameters parameters;
			parameters.statement_args = used;
			result = con.context->Query(std::move(statements[0]), parameters);
			if (result->HasError()) {
				return result;
			}
			if (step.name.empty()) {
				continue;
			}
			CreateLetTable(con, step.name, QuackapiNames(result->GetNames()), result->GetTypes());
			transaction.let_tables.push_back(step.name);
			Appender appender(con, Identifier(TEMP_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(step.name));
			while (auto chunk = result->Fetch()) {
				if (chunk->size() == 0) {
					break;
				}
				appender.AppendDataChunk(*chunk);
			}
			appender.Close();
		}
		transaction.Commit();
		return result;
	} catch (std::exception &ex) {
		return make_uniq<QueryResult>(ErrorData(ex));
	}
}

} // namespace duckdb
