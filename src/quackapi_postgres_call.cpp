#include "quackapi_postgres_call.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {

static bool IsPlainFunction(const FunctionExpression &function, const char *name) {
	return function.GetQualifiedName().Catalog().empty() && function.GetQualifiedName().Schema().empty() &&
	       function.FunctionName() == Identifier(name) && !function.Distinct() && !function.Filter() &&
	       (!function.OrderBy() || function.OrderBy()->orders.empty()) && !function.ExportState();
}

static bool ReadConstant(const ParsedExpression &expression, Value &result) {
	if (expression.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	result = expression.Cast<ConstantExpression>().GetLiteral().ToValue();
	return true;
}

static bool ReadArgument(const ParsedExpression &expression, QuackapiPostgresCall::Argument &result) {
	reference<const ParsedExpression> inner(expression);
	if (expression.GetExpressionClass() == ExpressionClass::CAST) {
		auto &cast = expression.Cast<CastExpression>();
		if (cast.IsTryCast()) {
			return false;
		}
		// Built-in types only: a type someone created can be dropped or changed later.
		result.cast_type = UnboundType::TryDefaultBind(cast.TargetType());
		if (result.cast_type.id() == LogicalTypeId::INVALID || result.cast_type.id() == LogicalTypeId::UNBOUND) {
			return false;
		}
		inner = cast.Child();
	}
	if (inner.get().GetExpressionClass() == ExpressionClass::PARAMETER) {
		result.parameter = inner.get().Cast<ParameterExpression>().Identifier();
		return true;
	}
	return ReadConstant(inner.get(), result.constant);
}

static bool ReadArguments(const ParsedExpression &expression, QuackapiPostgresCall &call) {
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &row = expression.Cast<FunctionExpression>();
	if (!IsPlainFunction(row, "row")) {
		return false;
	}
	for (auto &child : row.GetArguments()) {
		QuackapiPostgresCall::Argument argument;
		if (child.HasName() || !ReadArgument(child.GetExpression(), argument)) {
			return false;
		}
		call.arguments.push_back(std::move(argument));
	}
	call.has_params = true;
	return !call.arguments.empty();
}

//! The function call in `SELECT * FROM f(...)`, when the statement is exactly that.
static optional_ptr<const FunctionExpression> OnlyTableFunction(const SQLStatement &statement) {
	if (statement.type != StatementType::SELECT_STATEMENT) {
		return nullptr;
	}
	auto &query = *statement.Cast<SelectStatement>().node;
	if (query.type != QueryNodeType::SELECT_NODE || !query.modifiers.empty() || !query.cte_map.map.empty()) {
		return nullptr;
	}
	auto &node = query.Cast<SelectNode>();
	if (node.select_list.size() != 1 || node.where_clause || node.having || node.qualify || node.sample ||
	    !node.groups.group_expressions.empty() || !node.groups.grouping_sets.empty() ||
	    node.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return nullptr;
	}
	if (node.select_list[0]->GetExpressionClass() != ExpressionClass::STAR) {
		return nullptr;
	}
	auto &star = node.select_list[0]->Cast<StarExpression>();
	if (!star.RelationName().empty() || !star.ExcludeList().empty() || !star.ReplaceList().empty() ||
	    !star.RenameList().empty() || star.Expression() || star.IsColumns()) {
		return nullptr;
	}
	if (!node.from_table || node.from_table->type != TableReferenceType::TABLE_FUNCTION) {
		return nullptr;
	}
	auto &table = node.from_table->Cast<TableFunctionRef>();
	if (table.subquery || table.sample || !table.column_name_alias.empty() ||
	    table.with_ordinality != OrdinalityType::WITHOUT_ORDINALITY || !table.function ||
	    table.function->GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	return &table.function->Cast<FunctionExpression>();
}

shared_ptr<const QuackapiPostgresCall> QuackapiPostgresCall::TryCreate(Connection &con, const SQLStatement &statement) {
	auto function = OnlyTableFunction(statement);
	if (!function || !IsPlainFunction(*function, "postgres_query")) {
		return nullptr;
	}
	auto call = make_shared_ptr<QuackapiPostgresCall>();
	vector<string> positional;
	for (auto &argument : function->GetArguments()) {
		auto &expression = argument.GetExpression();
		Value constant;
		if (!argument.HasName()) {
			if (!ReadConstant(expression, constant) || constant.IsNull() ||
			    constant.type().id() != LogicalTypeId::VARCHAR) {
				return nullptr;
			}
			positional.push_back(StringValue::Get(constant));
		} else if (argument.GetName() == Identifier("params")) {
			if (call->has_params || !ReadArguments(expression, *call)) {
				return nullptr;
			}
		} else if (argument.GetName() == Identifier("use_transaction")) {
			if (!ReadConstant(expression, constant) || constant.IsNull() ||
			    constant.type().id() != LogicalTypeId::BOOLEAN) {
				return nullptr;
			}
			call->use_transaction = BooleanValue::Get(constant);
		} else {
			return nullptr;
		}
	}
	if (positional.size() != 2) {
		return nullptr;
	}
	call->database = std::move(positional[0]);
	call->sql = std::move(positional[1]);

	// 'force' treats max_connections as how many connections to keep, so borrowing one directly breaks no promise.
	// 'wait' and 'try' treat it as a limit, and a pool of size zero keeps nothing to borrow.
	auto pool = con.Query("SELECT acquire_mode = 'force' AND max_connections > 0 FROM postgres_configure_pool() "
	                      "WHERE lower(catalog_name) = lower(?)",
	                      Value(call->database));
	if (pool->HasError() || pool->RowCount() != 1) {
		return nullptr;
	}
	auto usable = pool->Fetch()->GetValue(0, 0);
	if (usable.IsNull() || !BooleanValue::Get(usable)) {
		return nullptr;
	}
	return std::move(call);
}

namespace {

//! The table function an unqualified name resolves to, unless it is a macro or has overloads to choose from.
shared_ptr<const TableFunction> FindTableFunction(ClientContext &context, const char *name) {
	auto entry =
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_FUNCTION_ENTRY, QualifiedName(Identifier(name))),
	                      OnEntryNotFound::RETURN_NULL);
	if (!entry || entry->type != CatalogType::TABLE_FUNCTION_ENTRY) {
		return nullptr;
	}
	auto &functions = entry->Cast<TableFunctionCatalogEntry>().functions;
	return functions.Size() == 1 ? functions.GetFunctionByOffset(0) : nullptr;
}

//! A bound call of one of the Postgres extension's table functions.
class PostgresFunctionCall {
public:
	PostgresFunctionCall(ClientContext &context, const shared_ptr<const TableFunction> &definition,
	                     const string &database, const string &sql, named_argument_map_t named)
	    : context(context), function(definition) {
		vector<Value> inputs {Value(database), Value(sql)};
		vector<LogicalType> no_types;
		vector<Identifier> no_names;
		TableFunctionRef ref;
		function.GetSignature().FillNamedDefaults(context, named);
		function.SetCallArguments(inputs, named);
		TableFunctionBindInput input(inputs, named, no_types, no_names, function.function_info.get(), nullptr, function,
		                             ref);
		bind_data = function.bind(context, input, types, names);
	}

	//! Sends the statement when it returns no columns; otherwise the first Scan() sends it.
	void Start() {
		vector<column_t> columns;
		for (idx_t i = 0; i < types.size(); i++) {
			columns.push_back(i);
		}
		TableFunctionInitInput input(bind_data.get(), std::move(columns), vector<idx_t>(), nullptr);
		global_state = function.init_global(context, input);
		ThreadContext thread(context);
		ExecutionContext execution(context, thread, nullptr);
		local_state = function.init_local(execution, input, global_state.get());
	}

	unique_ptr<ColumnDataCollection> Scan() {
		auto rows = make_uniq<ColumnDataCollection>(Allocator::Get(context), types);
		DataChunk chunk;
		chunk.Initialize(Allocator::Get(context), types);
		while (true) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			chunk.Reset();
			TableFunctionInput input(bind_data.get(), local_state.get(), global_state.get());
			function.function(context, input, chunk);
			if (chunk.size() == 0) {
				return rows;
			}
			rows->Append(chunk);
		}
	}

	vector<LogicalType> types;
	vector<Identifier> names;

private:
	ClientContext &context;
	BoundTableFunction function;
	unique_ptr<FunctionData> bind_data;
	unique_ptr<GlobalTableFunctionState> global_state;
	unique_ptr<LocalTableFunctionState> local_state;
};

//! A connection borrowed from the attached database's pool. Giving it back rolls back an open transaction and runs
//! DISCARD ALL, or closes the connection when that fails.
class BorrowedConnection {
public:
	BorrowedConnection(ClientContext &context, const string &database)
	    : context(context), database(database),
	      id(UBigIntValue::Get(Call("postgres_pin_connection", {Value(database)}))) {
	}
	~BorrowedConnection() {
		try {
			Call("postgres_close_pinned_connection", {Value(database), Value::UBIGINT(id)});
		} catch (...) { // NOLINT: only fails when the database is gone, and its connections with it
		}
	}
	BorrowedConnection(const BorrowedConnection &) = delete;
	BorrowedConnection &operator=(const BorrowedConnection &) = delete;

	void Execute(const shared_ptr<const TableFunction> &postgres_execute, const string &sql) {
		named_argument_map_t named;
		named["prepare"] = Value::BOOLEAN(false);
		named["connection"] = Value::UBIGINT(id);
		PostgresFunctionCall(context, postgres_execute, database, sql, std::move(named)).Start();
	}

	Value Id() const {
		return Value::UBIGINT(id);
	}

private:
	Value Call(const char *function, vector<Value> values) {
		vector<unique_ptr<Expression>> children;
		for (auto &value : values) {
			children.push_back(make_uniq<BoundConstantExpression>(std::move(value)));
		}
		FunctionBinder binder(context);
		auto bound = binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier(function), std::move(children));
		return ExpressionExecutor::EvaluateScalar(context, *bound, true);
	}

	ClientContext &context;
	const string &database;
	uint64_t id;
};

//! The statement DuckDB's Postgres extension opens a transaction with, for the options `database` was attached with.
bool BeginStatement(AttachedDatabase &database, string &result) {
	string isolation_level = "REPEATABLE READ";
	for (auto &option : database.GetAttachOptions()) {
		if (StringUtil::CIEquals(option.first, "isolation_level")) {
			isolation_level = StringUtil::Upper(option.second.ToString());
		}
	}
	if (isolation_level != "READ COMMITTED" && isolation_level != "REPEATABLE READ" &&
	    isolation_level != "SERIALIZABLE") {
		return false;
	}
	result = "BEGIN TRANSACTION ISOLATION LEVEL " + isolation_level + (database.IsReadOnly() ? " READ ONLY" : "");
	return true;
}

bool OnlyKeepsConnections(ClientContext &context) {
	Value mode;
	return context.TryGetCurrentSetting("pg_pool_acquire_mode", mode) && mode.ToString() == "force";
}

} // namespace

unique_ptr<QueryResult> QuackapiPostgresCall::TryExecute(Connection &con,
                                                         const identifier_map_t<BoundParameterData> &values) const {
	auto &context = *con.context;
	auto &logger = Logger::Get(context);
	// A transaction opened by middleware covers the handler too, and logs should show the handler's SQL.
	if (!con.IsAutoCommit() || con.HasActiveTransaction() || !OnlyKeepsConnections(context) ||
	    logger.ShouldLog(QueryLogType::NAME, QueryLogType::LEVEL) ||
	    logger.ShouldLog(MetricsLogType::NAME, MetricsLogType::LEVEL)) {
		return nullptr;
	}

	bool started = false;
	unique_ptr<QueryResult> result;
	try {
		context.RunFunctionInTransaction([&]() {
			auto postgres_query = FindTableFunction(context, "postgres_query");
			auto postgres_execute = FindTableFunction(context, "postgres_execute");
			auto attached = DatabaseManager::Get(context).GetDatabase(context, Identifier(database));
			string begin;
			if (!postgres_query || !postgres_execute || !attached ||
			    attached->GetCatalog().GetCatalogType() != "postgres" || !BeginStatement(*attached, begin) ||
			    (!use_transaction && attached->IsReadOnly())) {
				return;
			}
			named_argument_map_t named;
			if (has_params) {
				vector<Value> row;
				for (auto &argument : arguments) {
					Value value = argument.constant;
					if (!argument.parameter.empty()) {
						auto entry = values.find(argument.parameter);
						if (entry == values.end()) {
							return;
						}
						value = entry->second.GetValue();
					}
					if (argument.cast_type.id() != LogicalTypeId::INVALID) {
						value = value.CastAs(context, argument.cast_type);
					}
					row.push_back(std::move(value));
				}
				named["params"] = Value::TUPLE(std::move(row));
			}

			BorrowedConnection connection(context, database);
			named["connection"] = connection.Id();
			if (use_transaction) {
				connection.Execute(postgres_execute, begin);
			}
			unique_ptr<ColumnDataCollection> rows;
			vector<Identifier> names;
			{
				PostgresFunctionCall call(context, postgres_query, database, sql, std::move(named));
				names = call.names;
				started = true;
				call.Start();
				rows = call.Scan();
			}
			if (use_transaction) {
				connection.Execute(postgres_execute, "COMMIT");
			}
			result = make_uniq<QueryResult>(StatementType::SELECT_STATEMENT, StatementProperties(), std::move(names),
			                                std::move(rows), context.GetClientProperties());
		});
	} catch (std::exception &ex) {
		if (!started) {
			return nullptr;
		}
		return make_uniq<QueryResult>(ErrorData(ex));
	}
	return result;
}

} // namespace duckdb
