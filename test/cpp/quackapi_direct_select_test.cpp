// QuackapiDirectSelect must answer exactly as DuckDB does, or step aside.
#include "quackapi_direct_select.hpp"

#include "duckdb.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include <iostream>

using namespace duckdb;

namespace {

using Parameters = identifier_map_t<BoundParameterData>;

int failures = 0;

void Check(bool ok, const string &sql, const string &what) {
	if (!ok) {
		failures++;
		std::cerr << "FAIL: " << sql << ": " << what << "\n";
	}
}

unique_ptr<QueryResult> Direct(Connection &con, const string &sql, const Parameters &parameters, bool &applicable) {
	auto statements = con.ExtractStatements(sql);
	applicable = QuackapiDirectSelect::IsCandidate(*statements[0]);
	return applicable ? QuackapiDirectSelect::TryRun(con, *statements[0], parameters, applicable) : nullptr;
}

unique_ptr<QueryResult> Native(Connection &con, const string &sql, Parameters parameters) {
	QueryParameters query_parameters;
	query_parameters.statement_args = parameters;
	return con.context->Query(std::move(con.ExtractStatements(sql)[0]), query_parameters);
}

void Same(Connection &con, const string &sql, const Parameters &parameters = Parameters()) {
	bool applicable;
	auto direct = Direct(con, sql, parameters, applicable);
	auto native = Native(con, sql, parameters);
	Check(!native->HasError(), sql, native->HasError() ? native->GetError() : "");
	Check(direct != nullptr, sql, "did not run directly");
	if (!direct || native->HasError()) {
		return;
	}
	Check(direct->GetNames() == native->GetNames(), sql, "names differ");
	Check(direct->GetTypes() == native->GetTypes(), sql, "types differ");
	auto got = direct->Fetch();
	auto want = native->Fetch();
	Check(got && want && got->size() == 1 && want->size() == 1, sql, "not one row");
	for (idx_t col = 0; got && want && col < want->ColumnCount(); col++) {
		Check(got->GetValue(col, 0).ToSQLString() == want->GetValue(col, 0).ToSQLString(), sql,
		      got->GetValue(col, 0).ToSQLString() + " instead of " + want->GetValue(col, 0).ToSQLString());
	}
	Check(!direct->Fetch(), sql, "more than one chunk");
}

//! `for_good`: the statement can never run directly, as opposed to this one request.
void StepsAside(Connection &con, const string &sql, bool for_good, const Parameters &parameters = Parameters()) {
	bool applicable;
	Check(!Direct(con, sql, parameters, applicable), sql, "ran directly");
	Check(applicable != for_good, sql, "wrong lasting verdict");
}

} // namespace

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	con.Query("CREATE TABLE t AS SELECT 1 AS id");
	con.Query("CREATE SEQUENCE s");
	con.Query("CREATE MACRO greet(x) AS 'hello ' || x");
	con.Query("CREATE MACRO first_id() AS (SELECT min(id) FROM t)");

	Same(con, "SELECT 'world' AS msg");
	Same(con, "SELECT 1, 1, NULL, NULL::VARCHAR AS \"Mixed Case\"");
	Same(con, "SELECT 1 + 2 * 3 AS a, 7 // 2 AS b, 7 / 2 AS c, 7 % 2 AS d, -(3) AS e, 1.10 * 3 AS f, 0.1 + 0.2 AS g");
	Same(con,
	     "SELECT 9223372036854775807 AS a, 170141183460469231731687303715884105727 AS b, 1e308 AS c, 'nan'::DOUBLE");
	Same(con, "SELECT 1 = 1, 1 < 2, NULL = 1, NULL IS NULL, 2 BETWEEN 1 AND 3, 5 IN (1, 5), 'ab' LIKE 'a%', "
	          "NULL IS DISTINCT FROM 1");
	Same(con, "SELECT true AND NULL, false OR NULL, NOT false, coalesce(NULL, 2), nullif(1, 1)");
	Same(con, "SELECT CASE WHEN true THEN 1 ELSE 'x'::INTEGER END AS lazy, CASE 2 WHEN 1 THEN 'a' WHEN 2 THEN 'b' END");
	Same(con, "SELECT TRY_CAST('x' AS INTEGER) AS t, '2026-01-02'::DATE AS d, '12:30'::TIME, 'abc'::BLOB, "
	          "'2026-01-02 03:04:05.678'::TIMESTAMP, 1.005::DECIMAL(5,2)");
	Same(con, "SELECT upper('a') || lower('B') || trim(' c '), length('héllo'), replace('aa', 'a', 'b'), concat('a', "
	          "1, NULL)");
	Same(con,
	     "SELECT {'a': 1, 'b': [1, NULL, 3], 'c': {'d': 'x'}} AS s, [] AS e, MAP {'k': 1} AS m, [1, 2][1], {'a': 5}.a");

	Same(con, "SELECT greet('x') AS g, 'a string too long to be stored inline in a vector' AS s");

	Parameters one;
	one[Identifier("id")] = BoundParameterData(Value::INTEGER(42));
	Same(con, "SELECT $id AS id, $id + 1 AS next, 'item ' || $id AS name", one);
	Parameters text;
	text[Identifier("id")] = BoundParameterData(Value("42"));
	Same(con, "SELECT $id::INTEGER AS id, $id AS raw", text);
	Parameters null;
	null[Identifier("id")] = BoundParameterData(Value());
	Same(con, "SELECT $id::INTEGER AS id, coalesce($id, 'none') AS raw", null);
	Parameters list;
	list[Identifier("id")] = BoundParameterData(Value::LIST(LogicalType::INTEGER, {Value::INTEGER(1), Value()}));
	Same(con, "SELECT $id AS ids, $id[1] AS head", list);

	// The clock is the transaction's, the same for the whole statement.
	bool applicable;
	auto clock = Direct(con, "SELECT now() = now(), now() > TIMESTAMPTZ '2020-01-01', uuid() <> uuid(), random() < 1",
	                    {}, applicable);
	Check(clock != nullptr, "now()", "did not run directly");
	if (clock) {
		auto row = clock->Fetch();
		for (idx_t col = 0; col < row->ColumnCount(); col++) {
			Check(row->GetValue(col, 0) == Value::BOOLEAN(true), "now()", "column " + to_string(col));
		}
	}
	// Inside a transaction, it is that transaction's.
	con.Query("BEGIN");
	Same(con, "SELECT now() AS n");
	con.Query("COMMIT");

	// Reads something, returns other than one row, or is not a SELECT.
	for (auto sql :
	     {"SELECT id FROM t", "SELECT 1 WHERE false", "SELECT 1 LIMIT 0", "SELECT 1 ORDER BY 1", "SELECT DISTINCT 1",
	      "SELECT 1 UNION ALL SELECT 2", "WITH c AS (SELECT 1) SELECT 1", "VALUES (1)",
	      "SELECT (SELECT max(id) FROM t)", "SELECT EXISTS (FROM t)", "SELECT first_id()", "SELECT count(*)",
	      "SELECT sum(1)", "SELECT row_number() OVER ()", "SELECT unnest([1, 2])", "INSERT INTO t VALUES (2)"}) {
		StepsAside(con, sql, true);
	}
	// Writes, or looks at the running query.
	for (auto sql : {"SELECT nextval('s')", "SELECT current_query()", "SELECT current_query_id()",
	                 "SELECT upper(current_query())", "SELECT [current_query()]",
	                 "SELECT CASE WHEN current_query() IS NULL THEN 1 END", "SELECT current_query() = 'x'"}) {
		StepsAside(con, sql, true);
	}
	auto next = con.Query("SELECT nextval('s')")->Fetch();
	Check(next->GetValue(0, 0) == Value::BIGINT(1), "nextval", "sequence moved");

	// Fails: DuckDB reports it. The next request may succeed.
	StepsAside(con, "SELECT 'x'::INTEGER", false);
	StepsAside(con, "SELECT 9223372036854775807 + 1", false);
	StepsAside(con, "SELECT missing_column", false);
	Parameters bad;
	bad[Identifier("id")] = BoundParameterData(Value("abc"));
	StepsAside(con, "SELECT $id::INTEGER AS id", false, bad);
	StepsAside(con, "SELECT $id::INTEGER AS id", false);
	Same(con, "SELECT $id::INTEGER AS id", text);

	// Something is watching queries, so there has to be one.
	for (auto type : {"QueryLog", "Metrics", "PhysicalOperator"}) {
		con.Query("CALL enable_logging('" + string(type) + "')");
		Connection watched(db);
		StepsAside(watched, "SELECT 1", false);
		con.Query("CALL disable_logging()");
	}
	// A log of warnings, as the DuckDB shell keeps, does not record queries.
	con.Query("CALL enable_logging(level := 'warning')");
	{
		Connection unwatched(db);
		Same(unwatched, "SELECT 1");
	}
	con.Query("CALL disable_logging()");
	con.Query("SET enable_profiling = 'no_output'");
	StepsAside(con, "SELECT 1", false);

	// The Postgres extension registers an optimizer, which has nothing to do for a handler without a scan.
	// A planner extension may change what a statement means, so it has its say.
	DuckDB extended(nullptr);
	auto &config = DBConfig::GetConfig(*extended.instance);
	OptimizerExtension optimizer;
	optimizer.optimize_function = [](OptimizerExtensionInput &, unique_ptr<LogicalOperator> &) {
	};
	OptimizerExtension::Register(config, optimizer);
	Connection with_optimizer(extended);
	Same(with_optimizer, "SELECT 'world' AS msg, 1 + 1 AS two");
	PlannerExtension planner;
	planner.post_bind_function = [](PlannerExtensionInput &, BoundStatement &) {
		throw PermissionException("not allowed");
	};
	PlannerExtension::Register(config, planner);
	Connection with_planner(extended);
	StepsAside(with_planner, "SELECT 'world' AS msg", false);

	if (failures == 0) {
		std::cout << "direct select matches DuckDB\n";
	}
	return failures == 0 ? 0 : 1;
}
