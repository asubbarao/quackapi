#include "quackapi_dependencies.hpp"

#include <algorithm>

#include "duckdb/catalog/catalog_entry/function_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner.hpp"

#include "quackapi_arrow.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_login.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_recording.hpp"
#include "quackapi_returns.hpp"
#include "quackapi_script.hpp"
#include "quackapi_table_routes.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

QuackapiFreshSearchPath::QuackapiFreshSearchPath(ClientContext &context, const string &tenant_database)
    : data(ClientData::Get(context)), other(QuackapiReplayDatabase::SearchPath(context)) {
	if (!tenant_database.empty()) {
		other->Set(CatalogSearchEntry(Identifier(tenant_database), Identifier(DEFAULT_SCHEMA)),
		           CatalogSetPathType::SET_DIRECTLY);
	}
	std::swap(data.catalog_search_path, other);
}

QuackapiFreshSearchPath::~QuackapiFreshSearchPath() {
	std::swap(data.catalog_search_path, other);
}

namespace {

QuackapiDependency DependencyOn(CatalogEntry &entry, const char *object_type) {
	QuackapiDependency dependency;
	dependency.object_type = object_type;
	dependency.database_name = entry.ParentCatalog().GetName().GetIdentifierName();
	dependency.schema_name = entry.ParentSchema().name.GetIdentifierName();
	dependency.object_name = entry.name.GetIdentifierName();
	return dependency;
}

void AddDependency(QuackapiHandlerPlan &plan, QuackapiDependency dependency) {
	for (auto &known : plan.dependencies) {
		if (known.object_type == dependency.object_type && known.database_name == dependency.database_name &&
		    known.schema_name == dependency.schema_name && known.object_name == dependency.object_name &&
		    known.column_name == dependency.column_name && known.write == dependency.write) {
			return;
		}
	}
	plan.dependencies.push_back(std::move(dependency));
}

//! `columns` empty: the table as a whole.
void AddTable(QuackapiHandlerPlan &plan, QuackapiDependency table, const vector<string> &columns) {
	if (columns.empty()) {
		AddDependency(plan, std::move(table));
		return;
	}
	for (auto &column : columns) {
		table.column_name = column;
		AddDependency(plan, table);
	}
}

void AddWrite(QuackapiHandlerPlan &plan, TableCatalogEntry &table, const vector<PhysicalIndex> &written) {
	auto dependency = DependencyOn(table, "table");
	dependency.write = true;
	vector<string> columns;
	for (auto &index : written) {
		columns.push_back(table.GetColumns().GetColumn(index).Name().GetIdentifierName());
	}
	AddTable(plan, std::move(dependency), columns);
}

//! Table functions that turn their arguments into rows and depend on nothing that can change.
bool ReadsOnlyItsArguments(const string &function) {
	static const unordered_set<string> NAMES = {"unnest", "range", "generate_series", "json_each", "json_tree"};
	return NAMES.count(function) > 0;
}

void CollectReads(QuackapiHandlerPlan &plan, LogicalGet &get) {
	vector<string> columns;
	for (auto &index : get.GetColumnIds()) {
		if (!index.IsVirtualColumn()) {
			columns.push_back(get.GetColumnName(index).GetIdentifierName());
		}
	}
	auto table = get.GetTable();
	if (table) {
		AddTable(plan, DependencyOn(*table, "table"), columns);
		return;
	}
	QuackapiDependency function;
	function.object_type = "function";
	function.object_name = get.function.GetDefinition()->GetName().GetIdentifierName();
	if (!ReadsOnlyItsArguments(function.object_name)) {
		AddTable(plan, std::move(function), columns);
	}
}

void CollectDependencies(QuackapiHandlerPlan &plan, LogicalOperator &op, const vector<string> &insert_columns) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET:
		CollectReads(plan, op.Cast<LogicalGet>());
		break;
	case LogicalOperatorType::LOGICAL_INSERT: {
		// The plan fills in the defaults of the columns that the statement leaves out, so ask the statement.
		auto &table = op.Cast<LogicalInsert>().table;
		vector<PhysicalIndex> written;
		for (auto &column : table.GetColumns().Physical()) {
			if (insert_columns.empty() ||
			    std::any_of(insert_columns.begin(), insert_columns.end(), [&](const string &name) {
				    return StringUtil::CIEquals(name, column.Name().GetIdentifierName());
			    })) {
				written.push_back(column.Physical());
			}
		}
		AddWrite(plan, table, written);
		break;
	}
	case LogicalOperatorType::LOGICAL_UPDATE: {
		auto &update = op.Cast<LogicalUpdate>();
		AddWrite(plan, update.table, update.columns);
		break;
	}
	case LogicalOperatorType::LOGICAL_DELETE:
		AddWrite(plan, op.Cast<LogicalDelete>().table, {});
		break;
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		AddWrite(plan, op.Cast<LogicalMergeInto>().table, {});
		break;
	case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
		plan.leaves_database = true;
		break;
	default:
		break;
	}
	for (auto &child : op.children) {
		if (child) {
			CollectDependencies(plan, *child, insert_columns);
		}
	}
}

//! Built-in functions that a SELECT can call to change settings or files, or to run SQL that is not planned here.
bool ChangesSomething(const string &function) {
	for (auto name : {"checkpoint", "force_checkpoint", "truncate_duckdb_logs", "write_log", "set_config",
	                  "query_result_cache_clear", "import_database", "copy_database", "add_parquet_key",
	                  "json_execute_serialized_sql", "register_external_resource", "register_external_resource_type",
	                  "create_external_resource", "destroy_external_resource", "deregister_external_resource"}) {
		if (function == name) {
			return true;
		}
	}
	return StringUtil::StartsWith(function, "enable_") || StringUtil::StartsWith(function, "disable_");
}

//! Quackapi's own functions that compute an answer or list what is there. The others send requests, change what is
//! registered, or use queues and logins.
bool IsHarmlessOfOurs(const string &function) {
	static const unordered_set<string> NAMES = {"quackapi_error",
	                                            "quackapi_body",
	                                            "quackapi_hash_password",
	                                            "quackapi_verify_password",
	                                            "quackapi_verify_auth",
	                                            "quackapi_sign_token",
	                                            "quackapi_routes",
	                                            "quackapi_streams",
	                                            "quackapi_middlewares",
	                                            "quackapi_groups",
	                                            "quackapi_auths",
	                                            "quackapi_logins",
	                                            "quackapi_oauth_clients",
	                                            "quackapi_oauth_grants",
	                                            "quackapi_queues",
	                                            "quackapi_lanes",
	                                            "quackapi_policies",
	                                            "quackapi_mounts",
	                                            "quackapi_mount_targets",
	                                            "quackapi_error_handlers",
	                                            "quackapi_statics",
	                                            "quackapi_hooks",
	                                            "quackapi_servers",
	                                            "quackapi_saved",
	                                            "quackapi_graphql_relations",
	                                            "quackapi_graphql_routes",
	                                            "quackapi_graphql_tables",
	                                            "quackapi_requests",
	                                            "quackapi_active_requests",
	                                            "quackapi_route_stats",
	                                            "quackapi_http_pool",
	                                            "quackapi_telemetry_status",
	                                            "quackapi_route_dependencies",
	                                            "quackapi_check",
	                                            "quackapi_reloads",
	                                            "quackapi_record_status",
	                                            "quackapi_recorded",
	                                            "quackapi_api_keys",
	                                            "quackapi_api_key_usage",
	                                            "quackapi_metrics",
	                                            "quackapi_metrics_text"};
	return NAMES.count(function) > 0;
}

//! Whether the function only computes, or reads what the SQL names. These extensions ship with DuckDB.
bool IsKnownToOnlyRead(const string &extension, const string &function) {
	static const unordered_set<string> SHIPPED = {"", "core_functions", "json", "icu", "parquet"};
	if (SHIPPED.count(extension) > 0) {
		return !ChangesSomething(function);
	}
	return extension == "quackapi" && IsHarmlessOfOurs(function);
}

//! Whether all that the statement can change is what is in databases. The plan tells which databases.
bool StaysInDatabase(const SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
	case StatementType::ALTER_STATEMENT:
		return true;
	case StatementType::CREATE_STATEMENT:
		return statement.Cast<CreateStatement>().info->type != CatalogType::SECRET_ENTRY;
	case StatementType::DROP_STATEMENT:
		return statement.Cast<DropStatement>().info->type != CatalogType::SECRET_ENTRY;
	default:
		return false;
	}
}

void CollectEntry(QuackapiHandlerPlan &plan, CatalogEntry &entry) {
	switch (entry.type) {
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
		if (entry.ParentCatalog().IsTemporaryCatalog()) {
			throw BinderException("%s is a temporary table of this connection, which requests cannot see",
			                      entry.name.GetIdentifierName());
		}
		if (entry.type == CatalogType::VIEW_ENTRY && !entry.internal) {
			AddDependency(plan, DependencyOn(entry, "view"));
		}
		return;
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		if (!entry.internal && !entry.ParentCatalog().IsSystemCatalog()) {
			AddDependency(plan, DependencyOn(entry, "macro"));
		}
		// The functions in its body are looked up as well.
		return;
	case CatalogType::SCALAR_FUNCTION_ENTRY:
	case CatalogType::TABLE_FUNCTION_ENTRY:
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
	case CatalogType::WINDOW_FUNCTION_ENTRY:
	case CatalogType::PRAGMA_FUNCTION_ENTRY:
	case CatalogType::COPY_FUNCTION_ENTRY: {
		auto name = entry.name.GetIdentifierName();
		auto extension = entry.extension_name.GetIdentifierName();
		if (IsKnownToOnlyRead(extension, name)) {
			return;
		}
		if (std::find(plan.outside_functions.begin(), plan.outside_functions.end(), name) ==
		    plan.outside_functions.end()) {
			plan.outside_functions.push_back(std::move(name));
		}
		return;
	}
	default:
		return;
	}
}

vector<string> InsertColumns(SQLStatement &statement) {
	vector<string> columns;
	if (statement.type == StatementType::INSERT_STATEMENT) {
		for (auto &column : statement.Cast<InsertStatement>().node->columns) {
			columns.push_back(column.GetIdentifierName());
		}
	}
	return columns;
}

//! What the request would bind: the declared type, or text.
LogicalType ParameterType(ClientContext &context, const QuackapiHandler &handler, const string &name) {
	for (auto &param : handler.params) {
		if (StringUtil::CIEquals(param.name, name) && !param.type_name.empty()) {
			if (QuackapiIsUpload(param)) {
				return param.type;
			}
			return TransformStringToLogicalType(param.type_name, context);
		}
	}
	return LogicalType::VARCHAR;
}

void SortByName(vector<QuackapiColumnShape> &columns) {
	std::sort(columns.begin(), columns.end(),
	          [](const QuackapiColumnShape &left, const QuackapiColumnShape &right) { return left.name < right.name; });
}

//! False when the type of a parameter decides what the statement means and it is not known without a value.
bool BindHandler(ClientContext &context, const SQLStatement &statement, const QuackapiHandler &handler,
                 bool typed_parameters, QuackapiHandlerPlan &plan) {
	Planner planner(context);
	planner.binder->SetBindingMode(BindingMode::PREPARE);
	planner.binder->SetCatalogLookupCallback([&](CatalogEntry &entry) { CollectEntry(plan, entry); });
	if (typed_parameters) {
		for (auto &parameter : statement.named_param_map) {
			auto &name = parameter.first;
			planner.parameter_data[name] =
			    BoundParameterData(Value(ParameterType(context, handler, name.GetIdentifierName())));
		}
	}
	auto copy = statement.Copy();
	const auto insert_columns = InsertColumns(*copy);
	planner.CreatePlan(std::move(copy));
	if (!planner.plan) {
		return false;
	}
	for (idx_t i = 0; i < planner.names.size(); i++) {
		plan.answer.push_back({planner.names[i].GetIdentifierName(), planner.types[i]});
	}
	for (auto &parameter : planner.value_map) {
		plan.parameters.push_back({parameter.first.GetIdentifierName(), parameter.second->return_type});
	}
	SortByName(plan.parameters);
	for (auto &database : planner.properties.modified_databases) {
		plan.modified_databases.push_back(database.first.GetIdentifierName());
	}
	plan.leaves_database = !StaysInDatabase(statement);
	plan.read_only = statement.type == StatementType::SELECT_STATEMENT && plan.modified_databases.empty();
	CollectDependencies(plan, *planner.plan, insert_columns);
	plan.read_only = plan.read_only && !plan.leaves_database;
	return true;
}

//! Whether `text` begins with the keyword WITH, and RECURSIVE after it. Returns where the next thing starts.
idx_t AfterWith(const string &text) {
	auto rest = text;
	if (!QuackapiConsumeKeyword(rest, "WITH")) {
		return 0;
	}
	QuackapiConsumeKeyword(rest, "RECURSIVE");
	return text.size() - rest.size();
}

//! `sql` with a stand-in for the table that a LET before it keeps: the same columns and no rows.
string WithLetTable(const string &sql, const string &name, const vector<QuackapiColumnShape> &columns) {
	vector<string> shape;
	for (auto &column : columns) {
		// A plain NULL goes with everything.
		const bool known = column.type.id() != LogicalTypeId::UNKNOWN && column.type.id() != LogicalTypeId::SQLNULL;
		shape.push_back((known ? "CAST(NULL AS " + column.type.ToString() + ")" : string("NULL")) + " AS " +
		                QuackapiQuoteIdentifier(column.name));
	}
	const auto table = QuackapiQuoteIdentifier(name) + " AS (SELECT " + StringUtil::Join(shape, ", ") + " WHERE false)";
	const auto text = QuackapiTrim(sql);
	const auto after = AfterWith(text);
	return after == 0 ? "WITH " + table + " " + text : text.substr(0, after) + " " + table + ", " + text.substr(after);
}

//! Adds what one statement of a script does to what the script does. The last one gives the answer.
void AddStep(QuackapiHandlerPlan &plan, QuackapiHandlerPlan step) {
	for (auto &dependency : step.dependencies) {
		AddDependency(plan, std::move(dependency));
	}
	for (auto &parameter : step.parameters) {
		if (std::none_of(plan.parameters.begin(), plan.parameters.end(),
		                 [&](const QuackapiColumnShape &known) { return known.name == parameter.name; })) {
			plan.parameters.push_back(std::move(parameter));
		}
	}
	auto add = [](vector<string> &all, vector<string> &more) {
		for (auto &name : more) {
			if (std::find(all.begin(), all.end(), name) == all.end()) {
				all.push_back(std::move(name));
			}
		}
	};
	add(plan.modified_databases, step.modified_databases);
	add(plan.outside_functions, step.outside_functions);
	plan.read_only = plan.read_only && step.read_only;
	plan.leaves_database = plan.leaves_database || step.leaves_database;
	plan.answer = std::move(step.answer);
}

//! Whether the error names something that is not there, rather than a value of the wrong type.
bool NamesSomethingMissing(const ErrorData &error) {
	if (error.Type() == ExceptionType::CATALOG) {
		return true;
	}
	auto subtype = error.ExtraInfo().find("error_subtype");
	return subtype != error.ExtraInfo().end() && subtype->second == "COLUMN_NOT_FOUND";
}

QuackapiHandlerPlan Broken(string detail) {
	QuackapiHandlerPlan plan;
	plan.status = QuackapiPlanStatus::BROKEN;
	plan.detail = std::move(detail);
	return plan;
}

QuackapiHandlerPlan Unknown(string detail) {
	QuackapiHandlerPlan plan;
	plan.status = QuackapiPlanStatus::UNKNOWN;
	plan.detail = std::move(detail);
	return plan;
}

} // namespace

static QuackapiHandlerPlan PlanStatement(ClientContext &context, const QuackapiHandler &handler, const string &sql);

//! Plans the statements of `AS $$ ...; ... $$` one after the other. None of them can change a table's columns.
static QuackapiHandlerPlan PlanScript(ClientContext &context, const QuackapiHandler &handler, const string &sql) {
	QuackapiHandlerPlan plan;
	plan.read_only = true;
	vector<std::pair<string, vector<QuackapiColumnShape>>> tables;
	for (auto &step : QuackapiScript::Parse(sql).steps) {
		auto text = step.sql;
		for (auto table = tables.rbegin(); table != tables.rend(); ++table) {
			text = WithLetTable(text, table->first, table->second);
		}
		auto planned = PlanStatement(context, handler, text);
		if (planned.status != QuackapiPlanStatus::OK) {
			return planned;
		}
		if (!step.name.empty()) {
			tables.emplace_back(step.name, planned.answer);
		}
		AddStep(plan, std::move(planned));
	}
	SortByName(plan.parameters);
	return plan;
}

bool QuackapiRequestSql(Connection &requests, const QuackapiHandler &handler, bool policies, string &sql,
                        string &error) {
	sql = handler.sql;
	// Who may sign in is asked before there is a caller, so it runs without policies.
	policies = policies && handler.kind != "auth" && handler.kind != "login";
	if (policies && handler.table_api && QuackapiTableRouteWrites(*handler.table_api)) {
		// These apply the policies themselves, which a write written by hand can't.
		if (!QuackapiTableWriteAllowed(*requests.context->db, *handler.table_api, handler.authenticated,
		                               handler.tenant_database)) {
			error = handler.authenticated
			            ? "answers 403: a trigger on the table that it writes reaches a protected table"
			            : "answers 403: a policy protects the table that it writes, and it does not REQUIRE a sign-in";
			return false;
		}
	} else if (policies) {
		bool denied = false;
		string policy_error;
		sql = RewriteHandlerWithPolicies(*requests.context->db, sql, handler.authenticated, denied, policy_error,
		                                 handler.tenant_database, false);
		if (!policy_error.empty()) {
			error = "answers 403: " + policy_error;
			return false;
		}
		if (denied) {
			error = "answers 403: a policy protects a table that it reads, and it does not REQUIRE a sign-in";
			return false;
		}
	}
	string exec_param;
	if (QuackapiExecRouteParam(handler.sql, exec_param)) {
		return true;
	}
	string body_type = handler.body_blob ? "BLOB" : "";
	if (!handler.body_blob && !handler.body_type.empty() &&
	    !QuackapiTypedBodySqlType(requests, handler.body_type, body_type, error)) {
		return false;
	}
	if (!body_type.empty()) {
		sql = QuackapiRewriteTypedBody(sql, body_type);
	}
	return true;
}

QuackapiHandlerPlan QuackapiPlanHandler(ClientContext &context, const QuackapiHandler &handler, const string &sql) {
	string exec_param;
	if (QuackapiExecRouteParam(sql, exec_param)) {
		return Unknown("runs SQL from the request");
	}
	if (handler.has_tenants && handler.tenant_database.empty()) {
		return Unknown("works in the database of a tenant, and none is attached");
	}
	if (handler.body_rows && handler.body_columns.empty()) {
		return Unknown("reads the columns that each request sends: declare them with BODY ARROW (<name> <type>, ...)");
	}
	if (handler.table_api && QuackapiTableRouteWrites(*handler.table_api)) {
		string write;
		unordered_map<string, string> parameter_columns;
		try {
			QuackapiFreshSearchPath search_path(context, handler.tenant_database);
			write = QuackapiTableWriteSql(context, *handler.table_api, parameter_columns);
		} catch (std::exception &ex) {
			return Broken(QuackapiWithoutSql(ErrorData(ex).Message()));
		}
		auto plan = PlanStatement(context, handler, write);
		for (auto &parameter : plan.parameters) {
			auto column = parameter_columns.find(parameter.name);
			if (column != parameter_columns.end()) {
				parameter.name = column->second;
			}
		}
		return plan;
	}
	auto plan = QuackapiScript::Is(sql) ? PlanScript(context, handler, sql) : PlanStatement(context, handler, sql);
	if (plan.status == QuackapiPlanStatus::OK && !handler.returns.empty()) {
		QuackapiAnswerColumns answer;
		for (auto &column : plan.answer) {
			answer.names.push_back(column.name);
			answer.types.push_back(column.type);
		}
		if (!QuackapiAnswersReturns(handler.returns, answer)) {
			plan.status = QuackapiPlanStatus::BROKEN;
			plan.detail = "answers other columns or types than its RETURNS declares";
		}
	}
	return plan;
}

static QuackapiHandlerPlan PlanStatement(ClientContext &context, const QuackapiHandler &handler, const string &sql) {
	bool typed_parameters = false;
	try {
		QuackapiFreshSearchPath search_path(context, handler.tenant_database);
		unique_ptr<QuackapiPlannedBody> body;
		if (handler.body_rows) {
			body = make_uniq<QuackapiPlannedBody>(context, handler.body_columns);
		}
		auto parser = Parser::GetBuiltinParser();
		try {
			parser.ParseQuery(sql);
		} catch (std::exception &ex) {
			// Extensions can add statements, and there is no public way to parse those without running them.
			return Unknown("is not in DuckDB's own syntax: " + QuackapiWithoutSql(ErrorData(ex).Message()));
		}
		if (parser.statements.size() != 1) {
			return Unknown("is not a single statement");
		}
		if (parser.statements[0]->type == StatementType::PRAGMA_STATEMENT) {
			return Unknown("is a PRAGMA");
		}
		QuackapiHandlerPlan plan;
		if (BindHandler(context, *parser.statements[0], handler, false, plan)) {
			return plan;
		}
		typed_parameters = true;
		plan = QuackapiHandlerPlan();
		if (BindHandler(context, *parser.statements[0], handler, true, plan)) {
			return plan;
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (!typed_parameters || NamesSomethingMissing(error)) {
			return Broken(QuackapiWithoutSql(error.Message()));
		}
	}
	return Unknown("needs the type of a parameter: declare it with PARAM");
}

static void SetAuth(DatabaseInstance &db, QuackapiHandler &handler, const string &require_auth) {
	handler.authenticated = !require_auth.empty();
	handler.has_tenants = QuackapiAuthHasTenants(db, require_auth);
	handler.tenant_database = handler.has_tenants ? QuackapiExampleTenantDatabase(db) : string();
}

static QuackapiHandler HandlerOf(DatabaseInstance &db, const QuackapiRoute &route) {
	QuackapiHandler handler;
	handler.kind = "route";
	handler.name = route.name;
	handler.method = route.method;
	handler.path = route.pattern;
	handler.sql = route.handler_sql;
	SetAuth(db, handler, route.require_auth);
	handler.group_name = route.group_name;
	handler.params = route.params;
	handler.body_type = route.body_type;
	handler.body_blob = route.body_blob;
	handler.body_rows = route.body_rows;
	handler.body_columns = route.body_columns;
	handler.returns = route.returns;
	handler.table_api = route.table_api;
	return handler;
}

bool QuackapiRouteOnlyReads(Connection &con, const QuackapiRoute &route) {
	const auto handler = HandlerOf(*con.context->db, route);
	string sql, error;
	if (!QuackapiRequestSql(con, handler, false, sql, error)) {
		return false;
	}
	QuackapiHandlerPlan plan;
	con.context->RunFunctionInTransaction([&]() { plan = QuackapiPlanHandler(*con.context, handler, sql); });
	return plan.status == QuackapiPlanStatus::OK && plan.read_only && plan.outside_functions.empty();
}

vector<QuackapiHandler> QuackapiRegisteredHandlers(DatabaseInstance &db) {
	vector<QuackapiHandler> handlers;
	auto &state = QuackapiState::Get(db);
	auto add = [&](const char *kind, const string &name, const string &sql) -> QuackapiHandler & {
		QuackapiHandler handler;
		handler.kind = kind;
		handler.name = name;
		handler.sql = sql;
		handlers.push_back(std::move(handler));
		return handlers.back();
	};
	for (auto &route : state.Snapshot<QuackapiRoute>()) {
		handlers.push_back(HandlerOf(db, route));
	}
	for (auto &stream : state.Snapshot<QuackapiStream>()) {
		auto &handler = add("stream", stream.name, stream.handler_sql);
		handler.method = stream.method;
		handler.path = stream.pattern;
		SetAuth(db, handler, stream.require_auth);
		handler.group_name = stream.group_name;
	}
	for (auto &middleware : state.Snapshot<QuackapiMiddleware>()) {
		auto &handler = add("middleware", middleware.name, middleware.handler_sql);
		handler.group_name = middleware.group_name;
		handler.authenticated = true;
	}
	for (auto &error_handler : state.Snapshot<QuackapiErrorHandler>()) {
		add("error handler", error_handler.name, error_handler.handler_sql);
	}
	for (auto &auth : state.Snapshot<QuackapiAuth>()) {
		if (!auth.users_sql.empty()) {
			add("auth", auth.name, auth.users_sql);
		}
	}
	for (auto &login : state.Snapshot<QuackapiLoginOptions>()) {
		if (!login.allow_sql.empty()) {
			add("login", login.name, login.allow_sql);
		}
	}
	auto mounts = state.Snapshot<QuackapiGraphqlRoute>();
	// The tables of /graphql have no mount of their own. Each is checked alone, under its name, to tell which one
	// broke.
	for (auto &table : state.Snapshot<QuackapiGraphqlTable>()) {
		QuackapiGraphqlRoute mount;
		mount.name = table.name;
		mount.method = "POST";
		mount.path = "/graphql";
		mount.tables = {table};
		mounts.push_back(std::move(mount));
	}
	for (auto &mount : mounts) {
		// A query picks its columns, so the mount depends on all of them: one STRUCT per table.
		vector<string> tables;
		for (auto &table : mount.tables) {
			// A route is a handler of its own.
			if (!table.is_route) {
				tables.push_back(SQLQuotedIdentifier::ToString(table.name));
			}
		}
		if (tables.empty()) {
			continue;
		}
		auto list = StringUtil::Join(tables, ", ");
		auto &handler = add("graphql", mount.name, "SELECT " + list + " FROM " + list);
		handler.method = mount.method;
		handler.path = mount.path;
		SetAuth(db, handler, mount.require_auth);
	}
	return handlers;
}

namespace {

using Row = QuackapiRow;

vector<Row> DependencyRows(ClientContext &context, const vector<Value> &) {
	vector<Row> rows;
	Connection requests(*context.db);
	for (auto &handler : QuackapiRegisteredHandlers(*context.db)) {
		string sql;
		string error;
		if (!QuackapiRequestSql(requests, handler, false, sql, error)) {
			continue;
		}
		auto plan = QuackapiPlanHandler(context, handler, sql);
		for (auto &dependency : plan.dependencies) {
			rows.push_back({Value(handler.name), Value(handler.kind), QuackapiTextOrNull(handler.method),
			                QuackapiTextOrNull(handler.path), Value(dependency.object_type),
			                QuackapiTextOrNull(dependency.database_name), QuackapiTextOrNull(dependency.schema_name),
			                Value(dependency.object_name), QuackapiTextOrNull(dependency.column_name),
			                Value(dependency.write ? "write" : "read")});
		}
	}
	return rows;
}

//! What a client would notice, "" when nothing.
string DescribeChanges(const vector<QuackapiColumnShape> &before, const vector<QuackapiColumnShape> &after,
                       const string &what) {
	vector<string> changes;
	auto find = [](const vector<QuackapiColumnShape> &shapes, const string &name) -> const QuackapiColumnShape * {
		for (auto &shape : shapes) {
			if (shape.name == name) {
				return &shape;
			}
		}
		return nullptr;
	};
	for (auto &old_shape : before) {
		auto new_shape = find(after, old_shape.name);
		if (!new_shape) {
			changes.push_back(what + " " + old_shape.name + " is gone");
		} else if (new_shape->type != old_shape.type) {
			changes.push_back(what + " " + old_shape.name + " is " + new_shape->type.ToString() + ", was " +
			                  old_shape.type.ToString());
		}
	}
	for (auto &new_shape : after) {
		if (!find(before, new_shape.name)) {
			changes.push_back(what + " " + new_shape.name + " is new");
		}
	}
	return StringUtil::Join(changes, "; ");
}

LogicalType AnswerType() {
	return LogicalType::LIST(LogicalType::STRUCT({{"name", LogicalType::VARCHAR}, {"type", LogicalType::VARCHAR}}));
}

Value AnswerValue(const vector<QuackapiColumnShape> &answer) {
	vector<Value> columns;
	for (auto &column : answer) {
		columns.push_back(Value::STRUCT({{"name", Value(column.name)}, {"type", Value(column.type.ToString())}}));
	}
	return Value::LIST(ListType::GetChildType(AnswerType()), std::move(columns));
}

vector<Row> CheckRows(ClientContext &context, const vector<Value> &) {
	vector<Row> rows;
	// Sees only what is committed, as requests do now.
	Connection requests(*context.db);
	for (auto &handler : QuackapiRegisteredHandlers(*context.db)) {
		string sql;
		string error;
		auto plan = QuackapiRequestSql(requests, handler, true, sql, error) ? QuackapiPlanHandler(context, handler, sql)
		                                                                    : Broken(error);
		string status = plan.status == QuackapiPlanStatus::BROKEN    ? "broken"
		                : plan.status == QuackapiPlanStatus::UNKNOWN ? "unknown"
		                                                             : "ok";
		auto detail = plan.detail;
		if (plan.status == QuackapiPlanStatus::OK) {
			// Differs only when the caller's transaction holds changes that are not committed.
			QuackapiHandlerPlan committed;
			requests.context->RunFunctionInTransaction(
			    [&]() { committed = QuackapiPlanHandler(*requests.context, handler, sql); });
			if (committed.status == QuackapiPlanStatus::OK) {
				auto columns = DescribeChanges(committed.answer, plan.answer, "column");
				auto parameters = DescribeChanges(committed.parameters, plan.parameters, "parameter");
				detail = columns + (columns.empty() || parameters.empty() ? "" : "; ") + parameters;
				if (!detail.empty()) {
					status = "changed";
				}
			}
		}
		rows.push_back({Value(handler.name), Value(handler.kind), QuackapiTextOrNull(handler.method),
		                QuackapiTextOrNull(handler.path), Value(status), QuackapiTextOrNull(detail),
		                plan.status == QuackapiPlanStatus::OK ? AnswerValue(plan.answer) : Value(AnswerType())});
	}
	return rows;
}

} // namespace

void RegisterQuackapiDependencyFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<Row>::Function("quackapi_route_dependencies", {},
	                                                        {{"name", LogicalType::VARCHAR},
	                                                         {"kind", LogicalType::VARCHAR},
	                                                         {"method", LogicalType::VARCHAR},
	                                                         {"path", LogicalType::VARCHAR},
	                                                         {"object_type", LogicalType::VARCHAR},
	                                                         {"database_name", LogicalType::VARCHAR},
	                                                         {"schema_name", LogicalType::VARCHAR},
	                                                         {"object_name", LogicalType::VARCHAR},
	                                                         {"column_name", LogicalType::VARCHAR},
	                                                         {"access", LogicalType::VARCHAR}},
	                                                        DependencyRows, QuackapiSameRow));
	QuackapiRegister(loader, QuackapiListing<Row>::Function("quackapi_check", {},
	                                                        {{"name", LogicalType::VARCHAR},
	                                                         {"kind", LogicalType::VARCHAR},
	                                                         {"method", LogicalType::VARCHAR},
	                                                         {"path", LogicalType::VARCHAR},
	                                                         {"status", LogicalType::VARCHAR},
	                                                         {"detail", LogicalType::VARCHAR},
	                                                         {"answer", AnswerType()}},
	                                                        CheckRows, QuackapiSameRow));
}

} // namespace duckdb
