#include "quackapi_tenant.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "quackapi_answer.hpp"
#include "quackapi_clause.hpp"

namespace duckdb {

namespace {

//! Fixed, so that no claim can name a database that is not a tenant's, such as `main` or `system`.
constexpr const char *TENANT_PREFIX = "tenant_";
constexpr const char *TENANT_STATE = "quackapi.tenant";
constexpr idx_t MAX_TENANT_BYTES = 64;

struct TenantState : public ClientContextState {
	explicit TenantState(string database_p) : database(std::move(database_p)) {
	}
	const string database;
};

//! Refuses the database of another tenant, in the same words whether or not there is one.
void CheckDatabase(const TenantState &state, const string &name) {
	if (QuackapiIsTenantDatabase(name) && !StringUtil::CIEquals(name, state.database)) {
		QuackapiThrowAnswer(403, "This request may not use another tenant's database");
	}
}

//! Runs after every bind on every connection, and again whenever a statement is planned with new values.
void CheckTenant(PlannerExtensionInput &input, BoundStatement &) {
	auto state = input.context.registered_state->Get<TenantState>(TENANT_STATE);
	if (!state) {
		return;
	}
	auto &properties = input.binder.GetStatementProperties();
	for (auto &entry : properties.read_databases) {
		CheckDatabase(*state, entry.first.GetIdentifierName());
	}
	for (auto &entry : properties.modified_databases) {
		CheckDatabase(*state, entry.first.GetIdentifierName());
	}
}

//! What quackapi stores for everybody (the answers of jobs and of repeated requests, saved definitions), and
//! DuckDB's lists of every database.
bool HoldsOtherTenants(CatalogEntry &entry) {
	return entry.internal || StringUtil::StartsWith(StringUtil::Lower(entry.name.GetIdentifierName()), "quackapi_") ||
	       entry.ParentSchema().name == "_quackapi";
}

void CheckShared(CatalogEntry &entry) {
	if (HoldsOtherTenants(entry)) {
		QuackapiThrowAnswer(403, "This request may not read " + entry.name.GetIdentifierName() +
		                             ", which is not one tenant's");
	}
}

struct QueryTableInfo : public TableFunctionInfo {
	explicit QueryTableInfo(table_function_bind_replace_t bind_p) : bind(bind_p) {
	}
	const table_function_bind_replace_t bind;
};

//! query_table() takes its names from the request. DuckDB opens one that is no table as a file, and a file can be
//! another tenant's database.
unique_ptr<TableRef> BindQueryTable(ClientContext &context, TableFunctionBindInput &input) {
	auto result = input.info->Cast<QueryTableInfo>().bind(context, input);
	auto state = context.registered_state->Get<TenantState>(TENANT_STATE);
	if (!state) {
		return result;
	}
	auto &binder = *input.binder;
	ParsedExpressionIterator::EnumerateTableRefChildren(
	    *result, [](unique_ptr<ParsedExpression> &) {},
	    [&](TableRef &ref) {
		    if (ref.type != TableReferenceType::BASE_TABLE) {
			    return;
		    }
		    auto &table = ref.Cast<BaseTableRef>();
		    auto &name = table.GetQualifiedName();
		    if (binder.GetCTEBinding(BindingAlias(name.Schema(), table.Table()))) {
			    return;
		    }
		    for (idx_t i = 0; i + 1 < name.Path().size(); i++) {
			    CheckDatabase(*state, name.Path()[i].GetIdentifierName());
		    }
		    auto entry = binder.EntryRetriever().GetEntry(
		        EntryLookupInfo(CatalogType::TABLE_ENTRY, binder.BindTableName(name)), OnEntryNotFound::RETURN_NULL);
		    if (!entry) {
			    throw CatalogException("Table with name %s does not exist", table.Table().GetIdentifierName());
		    }
		    CheckShared(*entry);
	    });
	return result;
}

struct TableContentsInfo : public TableFunctionInfo {
	explicit TableContentsInfo(table_function_bind_t bind_p) : bind(bind_p) {
	}
	const table_function_bind_t bind;
};

//! These read a table by name too: its smallest and largest values, or some of its rows.
unique_ptr<FunctionData> BindTableContents(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &types, vector<Identifier> &names) {
	QualifiedName name;
	string error;
	if (!QuackapiGetTenant(context).empty() && !input.inputs[0].IsNull() &&
	    QualifiedName::TryParse(input.inputs[0].GetValue<string>(), name, error)) {
		CatalogEntryRetriever retriever(context);
		CheckShared(Catalog::GetEntry<TableCatalogEntry>(context, Binder::BindTableName(retriever, name)));
	}
	return input.info->Cast<TableContentsInfo>().bind(context, input, types, names);
}

} // namespace

bool QuackapiIsTenantDatabase(const string &name) {
	return StringUtil::StartsWith(StringUtil::Lower(name), TENANT_PREFIX);
}

string QuackapiFindTenantDatabase(DatabaseInstance &db, const string &claim) {
	if (claim.empty() || claim.size() > MAX_TENANT_BYTES) {
		return "";
	}
	for (char c : claim) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_' && c != '-') {
			return "";
		}
	}
	const auto name = TENANT_PREFIX + claim;
	auto database = db.GetDatabaseManager().GetDatabase(Identifier(name));
	// DuckDB ignores case in names and identity providers do not: `Acme` and `acme` are two tenants.
	if (!database || database->GetName().GetIdentifierName() != name || !database->GetCatalog().IsDuckCatalog()) {
		return "";
	}
	return name;
}

string QuackapiExampleTenantDatabase(DatabaseInstance &db) {
	string example;
	for (auto &database : db.GetDatabaseManager().GetDatabases()) {
		auto &name = database->GetName().GetIdentifierName();
		if (QuackapiIsTenantDatabase(name) && database->GetCatalog().IsDuckCatalog() &&
		    (example.empty() || name < example)) {
			example = name;
		}
	}
	return example;
}

void QuackapiEnterTenant(Connection &connection, const string &database) {
	if (database.empty()) {
		return;
	}
	auto &context = *connection.context;
	context.registered_state->Insert(TENANT_STATE, make_shared_ptr<TenantState>(database));
	// The shared database is not on the path: a table that this tenant lacks must not be found there instead.
	auto &data = ClientData::Get(context);
	data.default_database = Identifier(database);
	data.catalog_search_path->Set(CatalogSearchEntry(Identifier(database), DEFAULT_SCHEMA),
	                              CatalogSetPathType::SET_DIRECTLY);
	// The error for a missing table suggests tables of the same name elsewhere, and so would name other tenants.
	ClientConfig::GetConfig(context).user_settings.SetUserSetting(CatalogErrorMaxSchemasSetting::SettingIndex,
	                                                              Value::UBIGINT(0));
}

string QuackapiGetTenant(ClientContext &context) {
	auto state = context.registered_state->Get<TenantState>(TENANT_STATE);
	return state ? state->database : string();
}

string QuackapiSharedPrefix(Connection &connection) {
	auto &context = *connection.context;
	if (QuackapiGetTenant(context).empty()) {
		return string();
	}
	const auto shared = DatabaseManager::Get(context).GetDefaultDatabase();
	return QuackapiQuoteIdentifier(shared.GetIdentifierName()) + "." + DEFAULT_SCHEMA + ".";
}

void RegisterQuackapiTenant(ExtensionLoader &loader) {
	PlannerExtension extension;
	extension.post_bind_function = CheckTenant;
	PlannerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
	loader.GetTableFunction("query_table").functions.ApplyToFunctions([](TableFunction &function) {
		function.function_info = make_shared_ptr<QueryTableInfo>(function.bind_replace);
		function.bind_replace = BindQueryTable;
	});
	for (auto name : {"pragma_storage_info", "duckdb_table_sample"}) {
		loader.GetTableFunction(name).functions.ApplyToFunctions([](TableFunction &function) {
			function.function_info = make_shared_ptr<TableContentsInfo>(function.bind);
			function.bind = BindTableContents;
		});
	}
}

} // namespace duckdb
