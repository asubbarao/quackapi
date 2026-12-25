#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {

class ClientContext;
class Connection;
class DatabaseInstance;
class ExtensionLoader;

//===--------------------------------------------------------------------===//
// One database per tenant: CREATE AUTH ... JWT ( ..., TENANT_CLAIM 'org_id' )
//
// A verified token whose claim says `acme` works in the attached database `tenant_acme`, and in no other database
// whose name starts with `tenant_`. The database name travels as a string, empty when there is no tenant.
//===--------------------------------------------------------------------===//

//! The attached database for a claim's value. Empty when there is none, and the request must then be refused.
string QuackapiFindTenantDatabase(DatabaseInstance &db, const string &claim);
//! Any attached tenant's database, to check at CREATE time that a handler's SQL is right. Empty when there is none.
string QuackapiExampleTenantDatabase(DatabaseInstance &db);
//! `name` is the name of a tenant's database, whether or not one is attached.
bool QuackapiIsTenantDatabase(const string &name);

//! Unqualified names on `connection` mean `database` from here on, and statements that use another tenant's database
//! are refused. Does nothing when `database` is empty.
void QuackapiEnterTenant(Connection &connection, const string &database);
//! The database that QuackapiEnterTenant was given.
string QuackapiGetTenant(ClientContext &context);

//! What to write before the name of one of quackapi's own tables, which are in the shared database: empty on a
//! connection without a tenant.
string QuackapiSharedPrefix(Connection &connection);

//! Install the check on every statement, and on the names that query_table() is given.
void RegisterQuackapiTenant(ExtensionLoader &loader);

} // namespace duckdb
