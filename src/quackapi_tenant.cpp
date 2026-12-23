#include "quackapi_tenant.hpp"

#include "duckdb/catalog/catalog.hpp"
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
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/planner_extension.hpp"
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

//! Runs after every bind on every connection, and again whenever a statement is planned with new values.
void CheckTenant(PlannerExtensionInput &input, BoundStatement &) {
	auto state = input.context.registered_state->Get<TenantState>(TENANT_STATE);
	if (!state) {
		return;
	}
	auto check = [&](const Identifier &database) {
		auto &name = database.GetIdentifierName();
		if (QuackapiIsTenantDatabase(name) && !StringUtil::CIEquals(name, state->database)) {
			throw PermissionException("This request may not use another tenant's database");
		}
	};
	auto &properties = input.binder.GetStatementProperties();
	for (auto &entry : properties.read_databases) {
		check(entry.first);
	}
	for (auto &entry : properties.modified_databases) {
		check(entry.first);
	}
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

void RegisterQuackapiTenant(DatabaseInstance &db) {
	PlannerExtension extension;
	extension.post_bind_function = CheckTenant;
	PlannerExtension::Register(DBConfig::GetConfig(db), std::move(extension));
}

} // namespace duckdb
