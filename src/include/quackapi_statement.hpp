#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_saved.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

//! A parsed statement that changes definitions. quackapi_load() applies it to a copy of them.
struct QuackapiDefinitionStatement : public ParserExtensionParseData {
	virtual string Apply(ClientContext &context) = 0;
};

//! One family of quackapi statements (CREATE/DROP ROUTE, GROUP, AUTH, ...), from parse to its status row.
//!
//! STATEMENT is a plain copyable struct with the parsed clauses and
//!   static constexpr const char *FUNCTION   name of the table function the plan runs
//!   string ToString() const                 the statement as DuckDB prints it
//!   string Apply(ClientContext &context)    changes the registry and returns the status message
//!
//! Only Apply may touch the registry or run SQL: the binder holds the ClientContext lock.
template <class STATEMENT>
class QuackapiStatement {
public:
	using parse_t = quackapi_string_parse_t;

	static ParserExtensionParseResult Parsed(STATEMENT statement) {
		return ParserExtensionParseResult(make_uniq<ParseData>(std::move(statement)));
	}

	template <parse_t PARSE>
	static ParserExtension Extension() {
		ParserExtension extension;
		extension.parse_function = QuackapiTokenParse<PARSE>;
		extension.plan_function = Plan;
		return extension;
	}

private:
	struct ParseData : public QuackapiDefinitionStatement {
		explicit ParseData(STATEMENT statement_p) : statement(std::move(statement_p)) {
		}
		STATEMENT statement;

		unique_ptr<ParserExtensionParseData> Copy() const override {
			return make_uniq<ParseData>(statement);
		}
		string ToString() const override {
			return statement.ToString();
		}
		string Apply(ClientContext &context) override {
			return statement.Apply(context);
		}
	};

	//! Carries the statement from plan to bind.
	struct Info : public TableFunctionInfo {
		explicit Info(STATEMENT statement_p) : statement(std::move(statement_p)) {
		}
		STATEMENT statement;
	};

	struct BindData : public TableFunctionData {
		explicit BindData(STATEMENT statement_p) : statement(std::move(statement_p)) {
		}
		STATEMENT statement;
		bool finished = false;
	};

	static ParserExtensionPlanResult Plan(ParserExtensionInfo *, ClientContext &,
	                                      unique_ptr<ParserExtensionParseData> parse_data) {
		ParserExtensionPlanResult result;
		result.function = TableFunction(Identifier(STATEMENT::FUNCTION), {}, Exec, Bind);
		result.function.function_info =
		    make_shared_ptr<Info>(std::move(static_cast<ParseData &>(*parse_data).statement));
		result.requires_valid_transaction = false;
		result.return_type = StatementReturnType::QUERY_RESULT;
		return result;
	}

	static unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input,
	                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
		return_types.emplace_back(LogicalType::VARCHAR);
		names.emplace_back("status");
		return make_uniq<BindData>(input.info->Cast<Info>().statement);
	}

	static void Exec(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
		auto &bind_data = input.bind_data->CastNoConst<BindData>();
		if (bind_data.finished) {
			return;
		}
		auto message = QuackapiApplyStatement(context, [&]() {
			try {
				return bind_data.statement.Apply(context);
			} catch (std::exception &ex) {
				ErrorData error(ex);
				auto &text = error.RawMessage();
				const bool missing_table =
				    StringUtil::Contains(text, "does not exist") &&
				    (StringUtil::Contains(text, " with name ") || StringUtil::StartsWith(text, "Table "));
				if (context.transaction.IsAutoCommit() || !missing_table) {
					throw;
				}
				// SQL is checked on a connection of its own.
				throw InvalidInputException(
				    "%s\nWhat this transaction created cannot be used in a definition until COMMIT", text);
			}
		});
		output.data[0].SetValue(0, Value(message));
		output.SetChildCardinality(1);
		bind_data.finished = true;
	}
};

//! What DROP <kind> <name> does for most kinds.
template <class T>
string QuackapiDropDefinition(ClientContext &context, const string &name) {
	if (!QuackapiState::Get(*context.db).Drop<T>(name)) {
		throw InvalidInputException("%s \"%s\" does not exist", T::KIND.title, name);
	}
	return string("Dropped ") + T::KIND.name + " " + name;
}

//! CREATE [OR REPLACE] and DROP of a kind of definition that has a name.
//!
//! PARSE reads what comes after CREATE <kind> <name> and returns an error message, or an empty string. CREATE registers
//! the definition and returns the status message.
template <class T, string (*PARSE)(string &rest, T &definition),
          string (*CREATE)(ClientContext &context, T &definition, bool or_replace),
          string (*DROP)(ClientContext &context, const string &name) = QuackapiDropDefinition<T>>
struct QuackapiNamedStatement {
	static inline const string FUNCTION =
	    "quackapi_apply_" + StringUtil::Replace(StringUtil::Lower(T::KIND.noun), " ", "_");

	bool drop = false;
	bool or_replace = false;
	T definition;

	//! Leaves the secrets out.
	string ToString() const {
		return string(drop ? "DROP " : "CREATE ") + T::KIND.noun + " " + definition.name;
	}
	string Apply(ClientContext &context) {
		return drop ? DROP(context, definition.name) : CREATE(context, definition, or_replace);
	}

	static ParserExtensionParseResult Parse(ParserExtensionInfo *, const string &query) {
		const string noun = T::KIND.noun;
		auto rest = QuackapiTrim(query);
		QuackapiNamedStatement statement;
		string error;
		statement.drop = Consumes(
		    rest, [](string &text, const string &kind) { return QuackapiConsumePrefix(text, "DROP " + kind); });
		if (statement.drop) {
			error = QuackapiConsumeLastName(rest, "DROP " + noun, statement.definition.name);
		} else if (Consumes(rest, [&](string &text, const string &kind) {
			           return QuackapiConsumeCreate(text, kind, statement.or_replace);
		           })) {
			error = QuackapiConsumeName(rest, "CREATE " + noun, statement.definition.name);
			error = error.empty() ? PARSE(rest, statement.definition) : error;
		} else {
			// Not ours: the next parser says what is wrong with it.
			return ParserExtensionParseResult();
		}
		return error.empty() ? QuackapiStatement<QuackapiNamedStatement>::Parsed(std::move(statement))
		                     : ParserExtensionParseResult(error);
	}
	//! Whether the text starts with a noun of this kind, as `consume` reads it.
	template <class CONSUME>
	static bool Consumes(string &rest, CONSUME consume) {
		return consume(rest, T::KIND.noun) || (T::KIND.other_noun && consume(rest, T::KIND.other_noun));
	}
	static ParserExtension Extension() {
		return QuackapiStatement<QuackapiNamedStatement>::template Extension<Parse>();
	}
};

} // namespace duckdb
