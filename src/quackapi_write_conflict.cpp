#include "quackapi_write_conflict.hpp"

#include "quackapi_script.hpp"
#include "quackapi_state.hpp"

#include <chrono>
#include <mutex>
#include <random>
#include <thread>

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner.hpp"

#include "quackapi_arrow.hpp"

namespace duckdb {

namespace {

//! How long a request keeps trying. Short of the default query timeout, so that a row held by a long transaction
//! cannot occupy the workers for the whole of it.
constexpr int64_t QUACKAPI_WRITE_CONFLICT_RETRY_MS = 5000;
constexpr int64_t QUACKAPI_WRITE_CONFLICT_MAX_WAIT_US = 16000;
constexpr idx_t QUACKAPI_DUPLICATE_KEY_RUNS = 3;
//! Handlers take turns to run again, because of those that collide only one succeeds, and the others slow it down.
//! None waits longer than this for its turn, so a slow handler does not hold up the rest.
constexpr int64_t QUACKAPI_WRITE_CONFLICT_TURN_MS = 1000;

//! Volatile only because each call gives a new value, or raises. Running them again has no effect outside the
//! statement.
bool OnlyGeneratesValues(const string &function_name) {
	static const case_insensitive_set_t NAMES {"random",
	                                           "uuid",
	                                           "gen_random_uuid",
	                                           "uuidv4",
	                                           "uuidv7",
	                                           "nextval",
	                                           "currval",
	                                           "error",
	                                           "quackapi_error",
	                                           "quackapi_sign_token",
	                                           "quackapi_verify_auth",
	                                           "quackapi_hash_password"};
	return NAMES.count(function_name) > 0;
}

//! Table functions that only turn their arguments into rows, and do not say so with is_repeatable.
bool OnlyReadsArguments(const string &function_name) {
	static const case_insensitive_set_t NAMES {"unnest", "json_each", "json_tree"};
	return NAMES.count(function_name) > 0;
}

bool ExpressionCanRunAgain(const Expression &expression) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_FUNCTION: {
		auto &function = expression.Cast<BoundFunctionExpression>().Function();
		if (function.GetStability() == FunctionStability::VOLATILE &&
		    !OnlyGeneratesValues(function.GetName().GetIdentifierName())) {
			return false;
		}
		break;
	}
	case ExpressionClass::BOUND_AGGREGATE:
		if (expression.Cast<BoundAggregateExpression>().Function().GetStability() == FunctionStability::VOLATILE) {
			return false;
		}
		break;
	case ExpressionClass::BOUND_WINDOW: {
		auto &window = expression.Cast<BoundWindowExpression>();
		if ((window.AggregateFunction() && window.AggregateFunction()->GetStability() == FunctionStability::VOLATILE) ||
		    (window.WindowFunction() && window.WindowFunction()->GetStability() == FunctionStability::VOLATILE)) {
			return false;
		}
		break;
	}
	case ExpressionClass::BOUND_SUBQUERY:
		// Planning flattens subqueries into the operator tree. One that is left holds a plan not looked at here.
		return false;
	default:
		break;
	}
	bool result = true;
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { result = result && ExpressionCanRunAgain(child); });
	return result;
}

bool ExpressionsCanRunAgain(const vector<unique_ptr<Expression>> &expressions) {
	for (auto &expression : expressions) {
		if (expression && !ExpressionCanRunAgain(*expression)) {
			return false;
		}
	}
	return true;
}

//! Every operator is refused unless it is known to act only on the statement's own transaction.
bool PlanCanRunAgain(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_WINDOW:
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_DISTINCT:
	case LogicalOperatorType::LOGICAL_SAMPLE:
	case LogicalOperatorType::LOGICAL_PIVOT:
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
	case LogicalOperatorType::LOGICAL_DELIM_GET:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
	case LogicalOperatorType::LOGICAL_CTE_REF:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
	case LogicalOperatorType::LOGICAL_DELETE:
		break;
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = op.Cast<LogicalGet>();
		if (!get.GetTable() && (!get.function.is_repeatable || !get.function.is_repeatable(get.bind_data.get())) &&
		    !(get.bind_data && QuackapiScansRequestBody(*get.bind_data)) &&
		    !OnlyReadsArguments(get.function.GetName().GetIdentifierName())) {
			return false;
		}
		break;
	}
	// Column defaults are not among the expressions the visitor below lists.
	case LogicalOperatorType::LOGICAL_INSERT:
		if (!ExpressionsCanRunAgain(op.Cast<LogicalInsert>().bound_defaults)) {
			return false;
		}
		break;
	case LogicalOperatorType::LOGICAL_UPDATE:
		if (!ExpressionsCanRunAgain(op.Cast<LogicalUpdate>().bound_defaults)) {
			return false;
		}
		break;
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		if (!ExpressionsCanRunAgain(op.Cast<LogicalMergeInto>().bound_defaults)) {
			return false;
		}
		break;
	default:
		return false;
	}
	bool result = true;
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *expression) {
		result = result && (!*expression || ExpressionCanRunAgain(**expression));
	});
	for (auto &child : op.children) {
		result = result && PlanCanRunAgain(*child);
	}
	return result;
}

bool HandlesDuplicateKeys(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_MERGE_INTO ||
	    (op.type == LogicalOperatorType::LOGICAL_INSERT &&
	     op.Cast<LogicalInsert>().on_conflict_info.action_type != OnConflictAction::THROW)) {
		return true;
	}
	for (auto &child : op.children) {
		if (HandlesDuplicateKeys(*child)) {
			return true;
		}
	}
	return false;
}

//! DuckDB checks the index for a key added after the statement's snapshot, but an upsert looks for the row in the
//! snapshot. Two first upserts of one key can therefore end in this error, which the next run turns into an update.
bool IsDuplicateKey(const ErrorData &error) {
	return error.Type() == ExceptionType::CONSTRAINT && StringUtil::Contains(error.Message(), "Duplicate key");
}

//! An attached SQLite file has one writer. DuckDB reads the schema before it writes, and SQLite refuses to turn a
//! reader into the writer, without waiting, while another transaction writes or once one has committed. DuckDB passes
//! SQLite's message on in errors of these two types; a handler's own error() has another.
bool IsSqliteLock(const ErrorData &error) {
	return (error.Type() == ExceptionType::INVALID || error.Type() == ExceptionType::TRANSACTION) &&
	       StringUtil::Contains(error.Message(), "database is locked");
}

//! Planned again from the text, and only after a conflict, because the prepared statement keeps no logical plan.
//! Planning expands views and macros, so a call hidden in one is seen.
bool HandlerCanRunAgain(Connection &con, const string &sql, const identifier_map_t<BoundParameterData> &values,
                        bool &handles_duplicate_keys) {
	auto can_run_again = [&](const string &statement_sql) {
		auto statements = con.ExtractStatements(statement_sql);
		if (statements.size() != 1) {
			return false;
		}
		bool result = false;
		con.context->RunFunctionInTransaction([&]() {
			Planner planner(*con.context);
			for (auto &entry : statements[0]->named_param_map) {
				auto value = values.find(entry.first);
				if (value != values.end()) {
					planner.parameter_data[entry.first] = value->second;
				}
			}
			planner.CreatePlan(std::move(statements[0]));
			result = planner.plan && PlanCanRunAgain(*planner.plan);
			handles_duplicate_keys = handles_duplicate_keys || (planner.plan && HandlesDuplicateKeys(*planner.plan));
		});
		return result;
	};
	try {
		if (!QuackapiScript::Is(sql)) {
			return can_run_again(sql);
		}
		// The columns of a LET follow from the types that its parameters had.
		vector<QuackapiParamSpec> params;
		for (auto &value : values) {
			QuackapiParamSpec param;
			param.name = value.first.GetIdentifierName();
			param.type = value.second.GetValue().type();
			param.type_name = param.type.ToString();
			params.push_back(std::move(param));
		}
		bool result = true;
		QuackapiVisitScript(
		    con, QuackapiScript::Parse(sql), params,
		    [&](const QuackapiScript::Step &, const string &step_sql) { result = result && can_run_again(step_sql); });
		return result;
	} catch (std::exception &) {
		return false;
	}
}

} // namespace

bool QuackapiIsWriteConflict(const ErrorData &error_data) {
	if (!error_data.HasError()) {
		return false;
	}
	if (IsSqliteLock(error_data)) {
		return true;
	}
	if (error_data.Type() != ExceptionType::TRANSACTION) {
		return false;
	}
	// The words of DuckDB's own messages: "Conflict on tuple deletion!", "Conflict on update!", "Transaction conflict:
	// …", "Catalog write-write conflict …", and at commit "… another transaction has altered this table" and
	// "PRIMARY KEY or UNIQUE constraint violation". Other transaction errors are not cured by another run.
	auto error = StringUtil::Lower(error_data.Message());
	return StringUtil::Contains(error, "conflict") || StringUtil::Contains(error, "another transaction has") ||
	       StringUtil::Contains(error, "constraint violation");
}

//! See QuackapiExecuteHandler. `can_run_again` is asked only after a conflict.
static unique_ptr<QueryResult> ExecuteAgainOnConflict(const std::function<unique_ptr<QueryResult>()> &execute,
                                                      const std::function<bool(bool &)> &can_run_again,
                                                      const std::function<bool()> &stop) {
	auto result = execute();
	auto failed = [&](bool (*with)(const ErrorData &)) {
		return result && result->HasError() && with(result->GetErrorObject());
	};
	if (!failed(QuackapiIsWriteConflict) && !failed(IsDuplicateKey)) {
		return result;
	}
	bool handles_duplicate_keys = false;
	if (!can_run_again(handles_duplicate_keys)) {
		return result;
	}
	// A key that is still a duplicate in later snapshots violates a constraint the upsert does not cover.
	idx_t duplicate_key_runs = handles_duplicate_keys ? QUACKAPI_DUPLICATE_KEY_RUNS : 0;
	string duplicate;
	auto lost_a_race = [&]() {
		if (failed(QuackapiIsWriteConflict)) {
			return true;
		}
		if (!failed(IsDuplicateKey)) {
			return false;
		}
		// A handler can look for a free key, such as max(id) + 1, and lose it to another request. With the newer
		// snapshot it finds another one. The same key twice in a row is a real duplicate.
		const auto previous = std::move(duplicate);
		duplicate = result->GetError();
		return duplicate != previous || (duplicate_key_runs > 0 && duplicate_key_runs-- > 0);
	};
	const auto give_up = std::chrono::steady_clock::now() + std::chrono::milliseconds(QUACKAPI_WRITE_CONFLICT_RETRY_MS);
	std::minstd_rand random(std::random_device {}());
	int64_t wait_us = 500;
	while (!stop() && std::chrono::steady_clock::now() < give_up && lost_a_race()) {
		// Randomized, so that requests that collided do not all come back at once.
		std::this_thread::sleep_for(
		    std::chrono::microseconds(std::uniform_int_distribution<int64_t>(wait_us / 4, wait_us)(random)));
		wait_us = MinValue<int64_t>(wait_us * 2, QUACKAPI_WRITE_CONFLICT_MAX_WAIT_US);
		static std::timed_mutex turn;
		std::unique_lock<std::timed_mutex> my_turn(turn, std::chrono::milliseconds(QUACKAPI_WRITE_CONFLICT_TURN_MS));
		if (stop()) {
			break;
		}
		auto next = execute();
		// An interrupt from `stop` during this run says less than the conflict that preceded it.
		if (next && next->HasError() && stop()) {
			break;
		}
		result = std::move(next);
	}
	return result;
}

unique_ptr<QueryResult> QuackapiExecuteHandler(Connection &con, const string &sql,
                                               const identifier_map_t<BoundParameterData> &values,
                                               const std::function<unique_ptr<QueryResult>()> &execute,
                                               const std::function<bool()> &stop) {
	return ExecuteAgainOnConflict(
	    execute,
	    [&](bool &handles_duplicate_keys) { return HandlerCanRunAgain(con, sql, values, handles_duplicate_keys); },
	    stop);
}

unique_ptr<QueryResult> QuackapiExecuteTransaction(Connection &con, const vector<QuackapiRanStatement> &ran,
                                                   const std::function<unique_ptr<QueryResult>()> &execute,
                                                   const std::function<bool()> &stop) {
	auto can_run_again = [&](bool &handles_duplicate_keys) {
		for (auto &statement : ran) {
			bool handles = false;
			if (!HandlerCanRunAgain(con, statement.sql, statement.values, handles)) {
				return false;
			}
			handles_duplicate_keys = handles_duplicate_keys || handles;
		}
		return true;
	};
	return ExecuteAgainOnConflict(execute, can_run_again, stop);
}

} // namespace duckdb
