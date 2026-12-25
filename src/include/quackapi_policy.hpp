#pragma once

#include "duckdb/common/enums/trigger_type.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

class DatabaseInstance;
class ExtensionLoader;

//! CREATE / DROP ROW ACCESS POLICY, CREATE / DROP MASKING POLICY,
//! ALTER TABLE … ADD/DROP ROW ACCESS POLICY, ALTER TABLE … SET/UNSET MASKING POLICY.
ParserExtension PolicyDdlParserExtension();

//! The first parameter of a policy's expression that is not a claim, as written, or an empty string. Its value would
//! come from the request, so the caller would choose what the policy compares with.
string QuackapiPolicyRequestParameter(const string &expression);

//! Refuses ALTER statements that rename a table or column away from its policy.
void RegisterQuackapiPolicyGuard(DatabaseInstance &db);

TableFunction GetQuackapiPoliciesFunction();

//! Rewrite handler SQL so parsed references to policy-bound base tables become
//! secure subqueries (row filter + column masks). Uses policy expressions as-is
//! ($claims_* remain named parameters for the caller's verified-claims binder).
//!
//! When policies are configured, sources whose base-table identity cannot be
//! safely rewritten (for example views and table macros) fail closed. For an
//! unauthenticated access `deny_unauthenticated` is set; otherwise
//! `policy_error` describes the rejected source for server-side logging only.
//! `tenant_database` is the caller's own database (QuackapiAuthResult::tenant_database), where unqualified names
//! resolve; empty without tenants. A policy on one tenant's table holds for every tenant's table of that name.
string RewriteHandlerWithPolicies(DatabaseInstance &db, const string &handler_sql, bool authenticated,
                                  bool &deny_unauthenticated, string &policy_error, const string &tenant_database);

//! The policies on one table, as SQL over its columns. $claims_* stay parameters for the claims binder.
struct QuackapiTablePolicy {
	bool bound = false;
	//! True for the rows the caller may see. Empty when no row access policy is bound.
	string row_filter;
	//! (column, what the caller sees in its place)
	vector<std::pair<string, string>> masks;
};

//! Look up the policies on `table_name`, a bare table or view name, for a request that reads it. False when a handler
//! that reads it would be refused.
bool QuackapiGetTableReadPolicy(DatabaseInstance &db, const string &table_name, bool authenticated,
                                const string &tenant_database, QuackapiTablePolicy &policy);

//! Look up the policies on `table_name`, a bare table name, for a request that writes to it. The caller applies them.
//! False when the request has to be refused, which is also so when a trigger that `event` fires reaches a protected
//! table.
bool QuackapiGetTableWritePolicy(DatabaseInstance &db, const string &table_name, TriggerEventType event,
                                 bool authenticated, const string &tenant_database, QuackapiTablePolicy &policy);

//! True when parsed handler SQL references a policy-bound table or an indirect
//! source that must be rejected while policies are active.
bool HandlerTouchesPoliciedTable(DatabaseInstance &db, const string &handler_sql, const string &tenant_database);

} // namespace duckdb
