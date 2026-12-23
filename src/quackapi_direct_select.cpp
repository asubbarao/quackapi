#include "quackapi_direct_select.hpp"

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/planner_extension.hpp"

namespace duckdb {

bool QuackapiDirectSelect::IsCandidate(const SQLStatement &statement) {
	if (statement.type != StatementType::SELECT_STATEMENT) {
		return false;
	}
	auto &query = *statement.Cast<SelectStatement>().node;
	if (query.type != QueryNodeType::SELECT_NODE || !query.modifiers.empty() || !query.cte_map.map.empty()) {
		return false;
	}
	auto &select = query.Cast<SelectNode>();
	return select.from_table && select.from_table->type == TableReferenceType::EMPTY_FROM && !select.where_clause &&
	       select.groups.group_expressions.empty() && select.groups.grouping_sets.empty() && !select.having &&
	       !select.qualify && !select.sample;
}

//! Built-in functions that only turn their arguments into a value, plus the clock and random ones.
//! Everything else runs through DuckDB: a function may write, call out, or look up the running query,
//! and its declared stability does not say so. Missing from this list means slower, never wrong.
static bool IsPureFunction(const BoundScalarFunction &function) {
	static const identifier_set_t PURE = {
	    // operators
	    "+", "-", "*", "/", "//", "%", "||", "~~", "!~~", "~~*", "!~~*",
	    // text
	    "concat", "concat_ws", "upper", "lower", "ucase", "lcase", "length", "len", "strlen", "trim", "ltrim", "rtrim",
	    "replace", "substring", "substr", "left", "right", "reverse", "contains", "starts_with", "prefix", "suffix",
	    "ends_with", "split_part", "string_split", "str_split", "regexp_matches", "regexp_replace", "regexp_extract",
	    "md5", "sha256", "format", "printf",
	    // numbers
	    "add", "subtract", "multiply", "divide", "mod", "abs", "round", "floor", "ceil", "ceiling", "sqrt", "pow",
	    "power", "greatest", "least", "random",
	    // nested values
	    "struct_pack", "row", "struct_extract", "struct_extract_at", "list_value", "list_pack", "list_extract",
	    "list_element", "array_extract", "map",
	    // JSON
	    "json_object", "json_array", "to_json", "json_quote", "json_extract", "json_extract_string",
	    // time and identifiers
	    "now", "current_timestamp", "get_current_timestamp", "transaction_timestamp", "current_date", "today",
	    "strftime", "date_trunc", "date_part", "epoch", "epoch_ms", "uuid", "gen_random_uuid", "uuidv4", "uuidv7",
	    "version"};
	return function.GetCatalogName() == Identifier::SystemCatalog() && PURE.find(function.GetName()) != PURE.end();
}

static bool IsPureExpression(const Expression &expression) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_PARAMETER:
	case ExpressionClass::BOUND_CASE:
	case ExpressionClass::BOUND_CONJUNCTION:
	case ExpressionClass::BOUND_OPERATOR:
		break;
	case ExpressionClass::BOUND_FUNCTION: {
		auto &function = expression.Cast<BoundFunctionExpression>();
		// Casts and comparisons are bound as functions that no catalog lists.
		if (!BoundCastExpression::IsCast(expression) && !BoundComparisonExpression::IsComparison(expression) &&
		    !IsPureFunction(function.Function())) {
			return false;
		}
		break;
	}
	default:
		return false;
	}
	bool pure = true;
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { pure = pure && IsPureExpression(child); });
	return pure;
}

//! Logs and profiles record queries, so a query must exist when any is active. Optimizer extensions
//! are not asked: they may only change how a plan runs, and here there is no plan to run. Attaching a
//! Postgres database registers one, to push work into scans. Planner extensions do run, in TryRun.
static bool IsObserved(ClientContext &context) {
	auto &logger = context.GetLogger();
	return QueryProfiler::Get(context).IsEnabled() || logger.ShouldLog(QueryLogType::NAME, QueryLogType::LEVEL) ||
	       logger.ShouldLog(MetricsLogType::NAME, MetricsLogType::LEVEL) ||
	       logger.ShouldLog(PhysicalOperatorLogType::NAME, PhysicalOperatorLogType::LEVEL) ||
	       logger.ShouldLog(TransactionLogType::NAME, TransactionLogType::LEVEL);
}

unique_ptr<QueryResult> QuackapiDirectSelect::TryRun(Connection &con, const SQLStatement &statement,
                                                     const identifier_map_t<BoundParameterData> &parameters,
                                                     bool &applicable) {
	for (auto &parameter : statement.named_param_map) {
		if (parameters.find(parameter.first) == parameters.end()) {
			return nullptr;
		}
	}
	auto &context = *con.context;
	unique_ptr<QueryResult> result;
	try {
		context.RunFunctionInTransaction([&]() {
			if (IsObserved(context)) {
				return;
			}
			// Planner::CreatePlan would build a whole Optimizer to bind one statement.
			identifier_map_t<BoundParameterData> values;
			for (auto &parameter : parameters) {
				values.emplace(parameter.first, BoundParameterData(parameter.second));
			}
			BoundParameterMap bound_parameters(values);
			auto binder = Binder::CreateBinder(context);
			binder->SetParameters(bound_parameters);
			auto copy = statement.Copy();
			auto bound = binder->Bind(*copy);
			if (bound_parameters.rebind) {
				return;
			}
			for (auto &extension : PlannerExtension::Iterate(context)) {
				if (extension.post_bind_function) {
					PlannerExtensionInput input {context, *binder, extension.planner_info.get()};
					extension.post_bind_function(input, bound);
				}
			}
			auto &properties = binder->GetStatementProperties();
			auto &plan = *bound.plan;
			if (plan.type != LogicalOperatorType::LOGICAL_PROJECTION || plan.children.size() != 1 ||
			    plan.children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN ||
			    !properties.modified_databases.empty()) {
				applicable = false;
				return;
			}
			for (auto &expression : plan.expressions) {
				if (!IsPureExpression(*expression)) {
					applicable = false;
					return;
				}
			}
			DataChunk row;
			row.Initialize(context, bound.types, 1);
			ExpressionExecutor executor(context, plan.expressions);
			executor.Execute(row);
			auto rows = make_uniq<ColumnDataCollection>(context, bound.types);
			rows->Append(row);
			context.InterruptCheck();
			result = make_uniq<QueryResult>(StatementType::SELECT_STATEMENT, properties, std::move(bound.names),
			                                std::move(rows), context.GetClientProperties());
		});
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (error.Type() == ExceptionType::INTERRUPT) {
			return make_uniq<QueryResult>(std::move(error));
		}
		// DuckDB reports every other failure itself, so its messages and error types stay the same.
		return nullptr;
	}
	return result;
}

} // namespace duckdb
