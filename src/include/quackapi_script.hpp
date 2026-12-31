#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include <functional>

namespace duckdb {

struct QuackapiParamSpec;
struct QuackapiRoute;
class SQLStatement;
struct StatementProperties;

//! Whether it inserts, updates, deletes or merges. A SELECT can, too: WITH added AS (INSERT ... RETURNING ...) SELECT
//! ...
bool QuackapiChangesData(const SQLStatement &statement);
//! The same for the SQL of a handler, which may be a script. False when it does not parse.
bool QuackapiChangesData(const string &handler_sql);

//! A handler of several statements, `AS $$ ...; ...; ... $$`. They run in order in one transaction and the last one
//! answers. `LET name AS <statement>` keeps a statement's rows as a table that the later statements can read.
struct QuackapiScript {
	struct Step {
		//! Empty unless the step is a LET.
		string name;
		string sql;
	};
	vector<Step> steps;
	//! Whether one of them does what QuackapiChangesData() asks about.
	bool changes_data = false;

	//! True for a handler written between dollar quotes. `AS $sql`, which runs the caller's SQL, is not one.
	static bool Is(const string &handler_sql);
	//! The statements of a handler for which Is() holds. Throws when one of them cannot be part of a handler.
	static QuackapiScript Parse(const string &handler_sql);
	//! A handler that Parse() reads back into the same statements.
	string ToString() const;
	//! The part of a script's text that is SQL, with every parameter in it.
	static string Body(const string &handler_sql);
};

//! The types a route declares for the parameters of its handler: its PARAMs, and $body when BODY gives it a type.
vector<QuackapiParamSpec> QuackapiDeclaredParams(Connection &con, const QuackapiRoute &route);
//! The SQL type of $body for a BODY TYPE. Throws when the declaration describes none.
string QuackapiBodySqlType(Connection &con, const string &body_type);

//! What a script needs and answers.
struct QuackapiScriptDescription {
	vector<string> names;
	vector<LogicalType> types;
	identifier_map_t<idx_t> named_parameters;
	case_insensitive_map_t<LogicalType> expected_types;
	//! Whether every statement only reads and writes versioned DuckDB catalogs, so that this may be remembered.
	bool versioned = true;
};

//! Plans every statement without running any. Throws what planning throws.
QuackapiScriptDescription QuackapiDescribeScript(Connection &con, const QuackapiScript &script,
                                                 const vector<QuackapiParamSpec> &params);

//! Runs the script in a transaction of its own, or in the caller's if one is open: all of it happens, or none.
unique_ptr<QueryResult> QuackapiRunScript(Connection &con, const QuackapiScript &script,
                                          const identifier_map_t<BoundParameterData> &values);

//! Calls `visit` with each statement while the tables of the LETs before it exist, then undoes everything.
void QuackapiVisitScript(Connection &con, const QuackapiScript &script, const vector<QuackapiParamSpec> &params,
                         const std::function<void(const QuackapiScript::Step &step, const string &sql)> &visit);

} // namespace duckdb
