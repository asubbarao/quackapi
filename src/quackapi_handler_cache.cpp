#include "quackapi_handler_cache.hpp"

#include "quackapi_script.hpp"
#include "quackapi_direct_select.hpp"
#include "quackapi_tenant.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

#include <algorithm>

namespace duckdb {

//! The same text means other tables, perhaps with other types, in each tenant's database.
static string CacheKey(Connection &con, const string &text) {
	auto tenant = QuackapiGetTenant(*con.context);
	return tenant.empty() ? text : tenant + '\0' + text;
}

QuackapiCatalogStamp QuackapiHandlerCache::Stamp(Connection &con) {
	QuackapiCatalogStamp stamp;
	auto &context = *con.context;
	const auto tenant = QuackapiGetTenant(context);
	try {
		context.RunFunctionInTransaction([&]() {
			stamp.default_database = DatabaseManager::GetDefaultDatabase(context);
			bool default_versioned = false;
			for (auto &database : DatabaseManager::Get(context).GetDatabases()) {
				// A handler never uses another tenant's database, and there may be thousands.
				if (!tenant.empty() && database->GetName() != Identifier(tenant) &&
				    QuackapiIsTenantDatabase(database->GetName().GetIdentifierName())) {
					continue;
				}
				auto &catalog = database->GetCatalog();
				// Asking an external catalog could open a remote transaction. A handler that reads one
				// expires or is never stored, so it only matters here as the place unqualified names resolve.
				if (!catalog.IsDuckCatalog()) {
					continue;
				}
				auto version = catalog.GetCatalogVersion(context);
				if (!version.IsValid()) {
					continue;
				}
				stamp.versions.emplace_back(catalog.GetOid(), version.GetIndex());
				if (database->GetName() == stamp.default_database) {
					default_versioned = true;
				}
			}
			std::sort(stamp.versions.begin(), stamp.versions.end());
			stamp.valid = default_versioned;
		});
	} catch (std::exception &) {
		// For example a database detached underneath us: describe the handler afresh.
		stamp.valid = false;
	}
	return stamp;
}

shared_ptr<const QuackapiHandlerSignature> QuackapiHandlerCache::Find(Connection &con, const string &handler) {
	const auto key = CacheKey(con, handler);
	std::lock_guard<std::mutex> guard(mutex);
	auto entry = entries.find(key);
	if (entry == entries.end() || std::chrono::steady_clock::now() >= entry->second->expires) {
		return nullptr;
	}
	return entry->second;
}

shared_ptr<const QuackapiHandlerNames>
QuackapiHandlerCache::ParameterNames(const string &sql, QuackapiHandlerNames (*scan)(const string &)) {
	{
		std::lock_guard<std::mutex> guard(mutex);
		auto entry = parameter_names.find(sql);
		if (entry != parameter_names.end()) {
			return entry->second;
		}
	}
	auto names = make_shared_ptr<const QuackapiHandlerNames>(scan(sql));
	std::lock_guard<std::mutex> guard(mutex);
	if (parameter_names.size() >= MAX_ENTRIES) {
		parameter_names.clear();
	}
	parameter_names[sql] = names;
	return names;
}

shared_ptr<const QuackapiUploadFields>
QuackapiHandlerCache::UploadFields(const string &sql, const vector<string> &uploads,
                                   QuackapiUploadFields (*split)(const string &, const vector<string> &)) {
	// Two routes may share a handler's text and differ in which of its parameters are files.
	string key;
	for (auto &upload : uploads) {
		key += StringUtil::Lower(upload);
		key += '\0';
	}
	key += sql;
	{
		std::lock_guard<std::mutex> guard(mutex);
		auto entry = upload_fields.find(key);
		if (entry != upload_fields.end()) {
			return entry->second;
		}
	}
	auto fields = make_shared_ptr<const QuackapiUploadFields>(split(sql, uploads));
	std::lock_guard<std::mutex> guard(mutex);
	if (upload_fields.size() >= MAX_ENTRIES) {
		upload_fields.clear();
	}
	upload_fields[key] = fields;
	return fields;
}

enum class CatalogTracking : uint8_t { VERSIONED, TIMED, NONE };

//! How a change to the catalogs a handler uses would be noticed.
static CatalogTracking Tracking(Connection &con, const StatementProperties &properties) {
	vector<Identifier> unversioned;
	for (auto &entry : properties.read_databases) {
		if (!entry.second.catalog_version.IsValid()) {
			unversioned.push_back(entry.first);
		}
	}
	for (auto &entry : properties.modified_databases) {
		if (!entry.second.identity.catalog_version.IsValid()) {
			unversioned.push_back(entry.first);
		}
	}
	for (auto &name : unversioned) {
		auto database = DatabaseManager::Get(*con.context).GetDatabase(name);
		if (!database || database->GetCatalog().GetCatalogType() != "postgres") {
			return CatalogTracking::NONE;
		}
	}
	return unversioned.empty() ? CatalogTracking::VERSIONED : CatalogTracking::TIMED;
}

const char *QuackapiHandlerCache::Store(Connection &con, const string &handler, const string &sql,
                                        const QuackapiCatalogStamp &stamp, const PreparedStatement &prepared) {
	if (!stamp.valid) {
		return "the default database does not say when its tables change";
	}
	const auto tracking = Tracking(con, prepared.GetStatementProperties());
	if (tracking == CatalogTracking::NONE) {
		return "it uses an attached database that does not say when its tables change";
	}
	switch (prepared.GetStatementType()) {
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
		break;
	default:
		return "only SELECT, INSERT, UPDATE, DELETE and MERGE are remembered";
	}
	auto statements = con.ExtractStatements(sql);
	// A PRAGMA expands into other statements each time it runs, so its text does not describe it.
	if (statements.size() != 1 || statements[0]->type != prepared.GetStatementType()) {
		return "it is several statements, or a PRAGMA, which expands into others each time it runs";
	}
	auto signature = make_shared_ptr<QuackapiHandlerSignature>();
	signature->statement = std::move(statements[0]);
	signature->named_parameters = prepared.GetNamedParameterMap();
	signature->expected_types = prepared.GetExpectedParameterTypes();
	signature->stamp = stamp;
	if (tracking == CatalogTracking::TIMED) {
		signature->expires = std::chrono::steady_clock::now() + POSTGRES_LIFETIME;
	}
	signature->postgres_call = QuackapiPostgresCall::TryCreate(con, *signature->statement);
	signature->direct = !QuackapiDirectSelect::Obstacle(*signature->statement);
	Insert(CacheKey(con, handler), std::move(signature));
	return nullptr;
}

void QuackapiHandlerCache::Store(Connection &con, const string &handler, const QuackapiCatalogStamp &stamp,
                                 const QuackapiScriptDescription &description) {
	if (!stamp.valid || !description.versioned) {
		return;
	}
	auto signature = make_shared_ptr<QuackapiHandlerSignature>();
	signature->named_parameters = description.named_parameters;
	signature->expected_types = description.expected_types;
	signature->stamp = stamp;
	Insert(CacheKey(con, handler), std::move(signature));
}

void QuackapiHandlerCache::Insert(const string &key, shared_ptr<const QuackapiHandlerSignature> signature) {
	std::lock_guard<std::mutex> guard(mutex);
	if (entries.size() >= MAX_ENTRIES && entries.find(key) == entries.end()) {
		entries.clear();
	}
	entries[key] = std::move(signature);
}

shared_ptr<const Expression> QuackapiHandlerCache::BodyTransform(Connection &con, const string &body_type,
                                                                 const QuackapiCatalogStamp &stamp) {
	const auto key = CacheKey(con, body_type);
	if (stamp.valid) {
		std::lock_guard<std::mutex> guard(mutex);
		auto entry = body_transforms.find(key);
		if (entry != body_transforms.end() && entry->second.first == stamp) {
			return entry->second.second;
		}
	}
	shared_ptr<const Expression> transform;
	con.context->RunFunctionInTransaction([&]() {
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0U));
		arguments.push_back(make_uniq<BoundConstantExpression>(Value(body_type)));
		FunctionBinder binder(*con.context);
		transform = shared_ptr<const Expression>(
		    binder.BindScalarFunction(DEFAULT_SCHEMA, "json_transform_strict", std::move(arguments)));
	});
	if (stamp.valid) {
		std::lock_guard<std::mutex> guard(mutex);
		if (body_transforms.size() >= MAX_ENTRIES && body_transforms.find(key) == body_transforms.end()) {
			body_transforms.clear();
		}
		body_transforms[key] = {stamp, transform};
	}
	return transform;
}

} // namespace duckdb
