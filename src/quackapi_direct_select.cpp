#include "quackapi_direct_select.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"

namespace duckdb {

QuackapiRequestTransaction::~QuackapiRequestTransaction() {
	Rollback();
}

void QuackapiRequestTransaction::Begin(Connection &con) {
	con.context->transaction.BeginTransaction();
	connection = &con;
}

void QuackapiRequestTransaction::Commit() {
	if (connection && connection->HasActiveTransaction()) {
		connection->context->transaction.Commit();
	}
	connection = nullptr;
}

void QuackapiRequestTransaction::Rollback() {
	try {
		if (connection && connection->HasActiveTransaction()) {
			connection->context->transaction.Rollback(nullptr);
		}
	} catch (std::exception &) {
		// An invalidated database cannot roll back either. The request has its own error to report.
	}
	connection = nullptr;
}

optional_ptr<DataChunk> QuackapiDirectResult::Next() {
	if (done) {
		return nullptr;
	}
	if (rows) {
		chunk.Reset();
		done = !rows->Scan(scan, chunk);
	} else {
		done = true;
	}
	if (chunk.size() == 0) {
		return nullptr;
	}
	chunk.Flatten();
	return &chunk;
}

const char *QuackapiDirectSelect::Obstacle(const SQLStatement &statement) {
	if (statement.type != StatementType::SELECT_STATEMENT) {
		return "it is not a SELECT";
	}
	auto &query = *statement.Cast<SelectStatement>().node;
	if (query.type != QueryNodeType::SELECT_NODE) {
		return "it combines queries, as UNION does";
	}
	if (!query.cte_map.map.empty()) {
		return "it has a WITH clause";
	}
	auto &select = query.Cast<SelectNode>();
	if (!select.from_table || !select.groups.group_expressions.empty() || !select.groups.grouping_sets.empty() ||
	    select.having || select.qualify || select.sample) {
		return "it groups, filters groups or samples";
	}
	if (select.from_table->type == TableReferenceType::EMPTY_FROM) {
		return !select.where_clause && query.modifiers.empty() ? nullptr : "it reads no table but filters or sorts";
	}
	if (select.from_table->type != TableReferenceType::BASE_TABLE) {
		return "it reads something other than one table, such as a join, subquery or table function";
	}
	if (!select.where_clause) {
		return "it reads a table without a WHERE clause";
	}
	if (query.modifiers.empty() ||
	    (query.modifiers.size() == 1 && query.modifiers[0]->type == ResultModifierType::LIMIT_MODIFIER)) {
		return nullptr;
	}
	return "it has ORDER BY or DISTINCT";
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

//! `obstacle` receives what is not pure.
static bool IsPureExpression(const Expression &expression, string &obstacle) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
		// Deeper references belong to a query around this one.
		if (expression.Cast<BoundColumnRefExpression>().Depth() == 0) {
			return true;
		}
		obstacle = "it refers to an outer query";
		return false;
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
			obstacle = "it calls " + function.Function().GetName().GetIdentifierName() +
			           ", which is not on quackapi's list of functions that only compute a value";
			return false;
		}
		break;
	}
	default:
		obstacle = "it has an aggregate, window, subquery, unnest or lambda";
		return false;
	}
	bool pure = true;
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { pure = pure && IsPureExpression(child, obstacle); });
	return pure;
}

//! Logs and profiles record queries, so a query must exist when any is active. Optimizer extensions
//! are not asked: they may only change how a plan runs, not what it returns, and what runs here is
//! constants or one DuckDB index scan. Attaching a Postgres database registers one, to push work into scans. Planner
//! extensions do run, in TryRun.
static bool IsObserved(ClientContext &context) {
	auto &logger = context.GetLogger();
	return QueryProfiler::Get(context).IsEnabled() || logger.ShouldLog(QueryLogType::NAME, QueryLogType::LEVEL) ||
	       logger.ShouldLog(MetricsLogType::NAME, MetricsLogType::LEVEL) ||
	       logger.ShouldLog(PhysicalOperatorLogType::NAME, PhysicalOperatorLogType::LEVEL) ||
	       logger.ShouldLog(TransactionLogType::NAME, TransactionLogType::LEVEL);
}

static bool ArePure(const vector<unique_ptr<Expression>> &expressions, string &obstacle) {
	for (auto &expression : expressions) {
		if (!IsPureExpression(*expression, obstacle)) {
			return false;
		}
	}
	return true;
}

namespace {

//! `SELECT <expressions> FROM <table> WHERE <predicates> [LIMIT <constant>]`, as the binder plans it.
struct TableLookup {
	optional_ptr<LogicalProjection> projection;
	optional_ptr<LogicalFilter> filter;
	optional_ptr<LogicalGet> get;
	idx_t limit = NumericLimits<idx_t>::Maximum();
};

//! An indexed column and the value it has to equal.
struct IndexedValue {
	ProjectionIndex column;
	Value value;
	bool unique;
};

} // namespace

//! Matches a plan that reads one ordinary DuckDB table and calls nothing but pure functions.
static bool MatchLookup(LogicalOperator &plan, TableLookup &lookup, string &obstacle) {
	obstacle = "DuckDB plans it as more than one filtered table";
	reference<LogicalOperator> node(plan);
	if (node.get().type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = node.get().Cast<LogicalLimit>();
		if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
		    limit.offset_val.Type() != LimitNodeType::UNSET) {
			obstacle = "it has an OFFSET, or a LIMIT that is not a number";
			return false;
		}
		lookup.limit = limit.limit_val.GetConstantValue();
		node = *node.get().children[0];
	}
	if (node.get().type != LogicalOperatorType::LOGICAL_PROJECTION || !ArePure(node.get().expressions, obstacle)) {
		return false;
	}
	lookup.projection = node.get().Cast<LogicalProjection>();
	node = *node.get().children[0];
	if (node.get().type != LogicalOperatorType::LOGICAL_FILTER || node.get().HasProjectionMap() ||
	    !ArePure(node.get().expressions, obstacle)) {
		return false;
	}
	lookup.filter = node.get().Cast<LogicalFilter>();
	node = *node.get().children[0];
	if (node.get().type != LogicalOperatorType::LOGICAL_GET) {
		return false;
	}
	auto &get = node.get().Cast<LogicalGet>();
	lookup.get = get;
	auto table = get.GetTable();
	if (!table || !table->IsDuckTable() || get.function.GetName() != "seq_scan" || !get.function.init_global ||
	    !get.function.init_local || !get.function.function || get.table_filters.HasFilters() || get.dynamic_filters ||
	    get.at_clause || get.extra_info.sample_options || get.ordinality_idx.IsValid() || !get.projection_ids.empty()) {
		obstacle = "it reads a view, or a table that is not stored by DuckDB";
		return false;
	}
	for (auto &column : get.GetColumnIds()) {
		if (column.IsVirtualColumn() || column.HasChildren()) {
			obstacle = "it reads rowid or part of a nested column";
			return false;
		}
	}
	return true;
}

//! The table column that `expression` is, bare or inside the cast the binder adds to compare it.
static optional_ptr<const BoundColumnRefExpression> ComparedColumn(const Expression &expression) {
	reference<const Expression> column(expression);
	if (BoundCastExpression::IsCast(expression)) {
		auto &cast = expression.Cast<BoundFunctionExpression>();
		if (!BoundCastExpression::SourceType(cast).IsIntegral() ||
		    !BoundCastExpression::TargetType(cast).IsIntegral()) {
			return nullptr;
		}
		column = BoundCastExpression::Child(cast);
	}
	if (column.get().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	return column.get().Cast<BoundColumnRefExpression>();
}

//! The indexed columns that a predicate sets equal to a value, unique ones first. `possible` is cleared
//! when no predicate compares an indexed column, whatever the values are.
static vector<IndexedValue> FindIndexedValues(ClientContext &context, const TableLookup &lookup, bool &possible) {
	vector<IndexedValue> result;
	possible = false;
	auto &table = lookup.get->GetTable()->Cast<DuckTableEntry>();
	auto indexes = table.GetStorage().GetDataTableInfo()->GetIndexes().GetStorageInfo();
	if (indexes.empty()) {
		return result;
	}
	for (auto &predicate : lookup.filter->expressions) {
		if (predicate->GetExpressionType() != ExpressionType::COMPARE_EQUAL ||
		    !BoundComparisonExpression::IsComparison(*predicate)) {
			continue;
		}
		auto &comparison = predicate->Cast<BoundFunctionExpression>();
		reference<const Expression> other(BoundComparisonExpression::Right(comparison));
		auto column = ComparedColumn(BoundComparisonExpression::Left(comparison));
		if (!column) {
			other = BoundComparisonExpression::Left(comparison);
			column = ComparedColumn(BoundComparisonExpression::Right(comparison));
		}
		if (!column || !other.get().IsFoldable()) {
			continue;
		}
		auto position = column->Binding().column_index;
		auto physical = table.GetColumn(lookup.get->GetColumnIndex(position).ToLogical()).Physical().index;
		bool indexed = false;
		bool unique = false;
		for (auto &index : indexes) {
			if (index.column_set.size() == 1 && index.column_set.count(physical)) {
				indexed = true;
				unique = unique || index.is_unique || index.is_primary;
			}
		}
		if (!indexed) {
			continue;
		}
		possible = true;
		auto value = ExpressionExecutor::EvaluateScalar(context, other.get());
		if (value.IsNull()) {
			continue;
		}
		if (value.type() != column->GetReturnType()) {
			// The column was widened to compare it. Narrow the value instead, if it survives that.
			auto narrow = value.DefaultTryCastAs(column->GetReturnType());
			if (!narrow || narrow->IsNull() || narrow->DefaultCastAs(value.type()) != value) {
				continue;
			}
			value = *narrow;
		}
		IndexedValue found {position, std::move(value), unique};
		result.insert(unique ? result.begin() : result.end(), std::move(found));
	}
	return result;
}

//! Points column references at the scanned chunk, as DuckDB's ColumnBindingResolver does.
static void ResolveColumns(unique_ptr<Expression> &expression) {
	ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
	    expression, [](BoundColumnRefExpression &column, unique_ptr<Expression> &target) {
		    target = make_uniq<BoundReferenceExpression>(column.GetAlias(), column.GetReturnType(),
		                                                 column.Binding().column_index.GetIndex());
	    });
}

//! Runs a lookup through DuckDB's own index scan, or returns null when no index narrows it down enough.
//! DuckDB then runs the query, with parallel scans and every optimizer rule.
static unique_ptr<ColumnDataCollection> RunLookup(ClientContext &context, TableLookup &lookup,
                                                  const vector<LogicalType> &types, bool &applicable) {
	// More rows than this gain from DuckDB's threads what they lose to its planner.
	static constexpr idx_t MAX_SCANNED_ROWS = 4 * STANDARD_VECTOR_SIZE;

	auto &get = *lookup.get;
	auto &predicates = lookup.filter->expressions;
	LogicalFilter::SplitPredicates(predicates);
	auto values = FindIndexedValues(context, lookup, applicable);
	if (values.empty()) {
		return nullptr;
	}

	auto &columns = get.GetColumnIds();
	const vector<idx_t> all_columns;
	auto &bind_data = get.bind_data->Cast<TableScanBindData>();
	TableFilterSet filters;
	unique_ptr<GlobalTableFunctionState> global_state;
	for (auto &candidate : values) {
		// DuckDB probes an index only when the scan has a single filter. The others are applied below.
		filters.ClearFilters();
		filters.PushFilter(candidate.column,
		                   ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_EQUAL, candidate.value));
		TableFunctionInitInput input(&bind_data, columns, all_columns, &filters);
		global_state = get.function.init_global(context, input);
		if (bind_data.is_index_scan) {
			break;
		}
		global_state.reset();
	}
	if (!global_state) {
		return nullptr;
	}
	ThreadContext thread(context);
	ExecutionContext execution(context, thread, nullptr);
	TableFunctionInitInput input(&bind_data, columns, all_columns, &filters);
	auto local_state = get.function.init_local(execution, input, global_state.get());

	auto &projections = lookup.projection->expressions;
	for (auto &projection : projections) {
		ResolveColumns(projection);
	}
	auto predicate = std::move(predicates[0]);
	for (idx_t i = 1; i < predicates.size(); i++) {
		predicate = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(predicate),
		                                                  std::move(predicates[i]));
	}
	ResolveColumns(predicate);

	vector<LogicalType> scan_types;
	for (auto &column : columns) {
		scan_types.push_back(get.GetColumnType(column));
	}
	DataChunk scanned;
	scanned.Initialize(context, scan_types);
	DataChunk projected;
	projected.Initialize(context, types);
	ExpressionExecutor filter(context, *predicate);
	ExpressionExecutor project(context, projections);
	SelectionVector selected(STANDARD_VECTOR_SIZE);
	auto rows = make_uniq<ColumnDataCollection>(context, types);
	idx_t scanned_rows = 0;
	while (rows->Count() < lookup.limit) {
		context.InterruptCheck();
		scanned.Reset();
		TableFunctionInput scan(&bind_data, local_state.get(), global_state.get());
		get.function.function(context, scan, scanned);
		if (scanned.size() == 0) {
			break;
		}
		scanned_rows += scanned.size();
		if (scanned_rows > MAX_SCANNED_ROWS) {
			return nullptr;
		}
		auto count = filter.SelectExpression(scanned, selected);
		count = MinValue<idx_t>(count, lookup.limit - rows->Count());
		if (count == 0) {
			continue;
		}
		scanned.Slice(selected, count);
		projected.Reset();
		project.Execute(scanned, projected);
		rows->Append(projected);
	}
	return rows;
}

//! The constant that the binder makes of a column which is only a parameter or a literal, as in `SELECT $a AS a, 'text'
//! AS b`. Null for any other column.
static unique_ptr<Expression> PlanValue(const ParsedExpression &column,
                                        const identifier_map_t<BoundParameterData> &parameters) {
	if (column.GetAlias().empty()) {
		return nullptr;
	}
	unique_ptr<BoundConstantExpression> value;
	if (column.GetExpressionClass() == ExpressionClass::PARAMETER) {
		auto parameter = parameters.find(column.Cast<ParameterExpression>().Identifier());
		if (parameter == parameters.end()) {
			return nullptr;
		}
		value = make_uniq<BoundConstantExpression>(parameter->second.GetValue());
	} else if (column.GetExpressionClass() == ExpressionClass::CONSTANT) {
		value = make_uniq<BoundConstantExpression>(column.Cast<ConstantExpression>().GetLiteral().ToValue());
	} else {
		return nullptr;
	}
	// The binder gives an untyped NULL a type, also inside a nested value.
	auto &type = value->GetReturnType();
	if (type.id() == LogicalTypeId::SQLNULL || type.id() == LogicalTypeId::UNKNOWN || type.IsNested()) {
		return nullptr;
	}
	value->SetAlias(column.GetAlias());
	return std::move(value);
}

//! Whether a column names something: another column of the same SELECT is all it could find here.
static bool NamesAColumn(const ParsedExpression &expression) {
	bool found = expression.GetExpressionClass() == ExpressionClass::COLUMN_REF ||
	             expression.GetExpressionClass() == ExpressionClass::STAR ||
	             expression.GetExpressionClass() == ExpressionClass::SUBQUERY;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { found = found || NamesAColumn(child); });
	return found;
}

static bool ReadsNothing(const LogicalOperator &plan) {
	return plan.type == LogicalOperatorType::LOGICAL_PROJECTION && plan.children.size() == 1 &&
	       plan.children[0]->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN;
}

//! Makes the plan that the binder makes of a SELECT that reads nothing, and hands the binder only the columns that are
//! more than a value which is already there. False when it takes the binder to plan the statement as a whole.
static bool PlanValues(Binder &binder, const SQLStatement &statement,
                       const identifier_map_t<BoundParameterData> &parameters, BoundStatement &bound) {
	if (QuackapiDirectSelect::Obstacle(statement)) {
		return false;
	}
	auto &select = statement.Cast<SelectStatement>().node->Cast<SelectNode>();
	if (select.from_table->type != TableReferenceType::EMPTY_FROM ||
	    select.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return false;
	}
	vector<unique_ptr<Expression>> columns;
	idx_t left = 0;
	for (auto &column : select.select_list) {
		columns.push_back(PlanValue(*column, parameters));
		if (!columns.back()) {
			if (NamesAColumn(*column)) {
				return false;
			}
			left++;
		}
	}
	if (left == columns.size()) {
		return false;
	}
	if (left > 0) {
		auto rest = make_uniq<SelectNode>();
		rest->from_table = make_uniq<EmptyTableRef>();
		for (idx_t i = 0; i < columns.size(); i++) {
			if (!columns[i]) {
				rest->select_list.push_back(select.select_list[i]->Copy());
			}
		}
		SelectStatement rest_statement;
		rest_statement.node = std::move(rest);
		SQLStatement &rest_sql = rest_statement;
		auto rest_bound = binder.Bind(rest_sql);
		// An aggregate or unnest makes another plan, and a macro may stand for either.
		if (!ReadsNothing(*rest_bound.plan) || rest_bound.plan->expressions.size() != left) {
			return false;
		}
		idx_t next = 0;
		for (auto &column : columns) {
			if (!column) {
				column = std::move(rest_bound.plan->expressions[next]);
				column->SetAlias(rest_bound.names[next++]);
			}
		}
	}
	for (auto &column : columns) {
		bound.names.push_back(column->GetAlias());
		bound.types.push_back(column->GetReturnType());
	}
	auto nothing = make_uniq<LogicalDummyScan>(binder.GenerateTableIndex());
	bound.plan = make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(columns));
	bound.plan->AddChild(std::move(nothing));
	binder.GetStatementProperties().return_type = StatementReturnType::QUERY_RESULT;
	return true;
}

//! Binds the statement as Planner::CreatePlan does, which would build a whole Optimizer for it. False when its types
//! depend on the values.
static bool BindStatement(ClientContext &context, const SQLStatement &statement,
                          const identifier_map_t<BoundParameterData> &parameters, shared_ptr<Binder> &binder,
                          BoundStatement &bound) {
	identifier_map_t<BoundParameterData> values;
	for (auto &parameter : parameters) {
		values.emplace(parameter.first, BoundParameterData(parameter.second));
	}
	BoundParameterMap bound_parameters(values);
	binder = Binder::CreateBinder(context);
	binder->SetParameters(bound_parameters);
	if (!PlanValues(*binder, statement, parameters, bound)) {
		// It may have bound a part before it gave up.
		binder = Binder::CreateBinder(context);
		binder->SetParameters(bound_parameters);
		auto copy = statement.Copy();
		bound = binder->Bind(*copy);
	}
	if (bound_parameters.rebind) {
		return false;
	}
	for (auto &extension : PlannerExtension::Iterate(context)) {
		if (extension.post_bind_function) {
			PlannerExtensionInput input {context, *binder, extension.planner_info.get()};
			extension.post_bind_function(input, bound);
		}
	}
	return true;
}

string QuackapiDirectSelect::Describe(Connection &con, const SQLStatement &statement,
                                      const case_insensitive_map_t<LogicalType> &types, bool &reads_table) {
	auto shape = Obstacle(statement);
	if (shape) {
		return shape;
	}
	identifier_map_t<BoundParameterData> samples;
	for (auto &parameter : statement.named_param_map) {
		auto type = types.find(parameter.first.GetIdentifierName());
		// 1 is a value of most types, and unlike NULL a usable LIMIT.
		Value sample(type == types.end() ? LogicalType(LogicalType::VARCHAR) : type->second);
		auto one = Value("1").DefaultTryCastAs(sample.type());
		samples.emplace(parameter.first, BoundParameterData(one ? *one : sample));
	}
	auto &context = *con.context;
	string obstacle;
	reads_table = false;
	context.RunFunctionInTransaction([&]() {
		if (IsObserved(context)) {
			obstacle = "DuckDB is logging or profiling queries, so there has to be one";
			return;
		}
		shared_ptr<Binder> binder;
		BoundStatement bound;
		TableLookup lookup;
		if (!BindStatement(context, statement, samples, binder, bound)) {
			obstacle = "its types depend on the values it is given";
		} else if (!binder->GetStatementProperties().modified_databases.empty()) {
			obstacle = "it changes data";
		} else if (ReadsNothing(*bound.plan)) {
			ArePure(bound.plan->expressions, obstacle);
		} else if (MatchLookup(*bound.plan, lookup, obstacle)) {
			reads_table = true;
			LogicalFilter::SplitPredicates(lookup.filter->expressions);
			bool possible;
			FindIndexedValues(context, lookup, possible);
			obstacle = possible ? "" : "no indexed column is compared with =";
		}
	});
	return obstacle;
}

unique_ptr<QuackapiDirectResult> QuackapiDirectSelect::TryRun(Connection &con, const SQLStatement &statement,
                                                              const identifier_map_t<BoundParameterData> &parameters,
                                                              bool &applicable) {
	for (auto &parameter : statement.named_param_map) {
		if (parameters.find(parameter.first) == parameters.end()) {
			return nullptr;
		}
	}
	auto &context = *con.context;
	auto result = make_uniq<QuackapiDirectResult>();
	bool ran = false;
	try {
		context.RunFunctionInTransaction([&]() {
			if (IsObserved(context)) {
				return;
			}
			shared_ptr<Binder> binder;
			BoundStatement bound;
			if (!BindStatement(context, statement, parameters, binder, bound)) {
				return;
			}
			auto &plan = *bound.plan;
			if (!binder->GetStatementProperties().modified_databases.empty()) {
				applicable = false;
				return;
			}
			TableLookup lookup;
			string obstacle;
			if (ReadsNothing(plan) && ArePure(plan.expressions, obstacle)) {
				result->executor = make_uniq<ExpressionExecutor>(context, plan.expressions);
				result->chunk.Initialize(context, bound.types, 1);
				result->executor->Execute(result->chunk);
				result->binder = std::move(binder);
				result->plan = std::move(bound.plan);
			} else if (MatchLookup(plan, lookup, obstacle)) {
				result->rows = RunLookup(context, lookup, bound.types, applicable);
				if (!result->rows) {
					return;
				}
				result->rows->InitializeScan(result->scan);
				result->rows->InitializeScanChunk(result->chunk);
			} else {
				applicable = false;
				return;
			}
			context.InterruptCheck();
			result->names = std::move(bound.names);
			result->types = std::move(bound.types);
			ran = true;
		});
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (error.Type() == ExceptionType::INTERRUPT) {
			result = make_uniq<QuackapiDirectResult>();
			result->error = std::move(error);
			return result;
		}
		// DuckDB reports every other failure itself, so its messages and error types stay the same.
		return nullptr;
	}
	return ran ? std::move(result) : nullptr;
}

} // namespace duckdb
