// QuackapiDirectSelect must answer exactly as DuckDB does, or step aside.
#include "quackapi_direct_select.hpp"

#include "duckdb.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include <cstdio>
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

unique_ptr<QuackapiDirectResult> Direct(Connection &con, const string &sql, const Parameters &parameters,
                                        bool &applicable) {
	auto statements = con.ExtractStatements(sql);
	applicable = QuackapiDirectSelect::IsCandidate(*statements[0]);
	return applicable ? QuackapiDirectSelect::TryRun(con, *statements[0], parameters, applicable) : nullptr;
}

unique_ptr<QueryResult> Native(Connection &con, const string &sql, Parameters parameters) {
	QueryParameters query_parameters;
	query_parameters.statement_args = parameters;
	return con.context->Query(std::move(con.ExtractStatements(sql)[0]), query_parameters);
}

template <class NEXT>
string Rows(NEXT next) {
	string rows;
	while (auto chunk = next()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
				rows += chunk->GetValue(col, row).ToSQLString() + "|";
			}
			rows += "\n";
		}
	}
	return rows;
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
	Check(direct->names == native->GetNames(), sql, "names differ");
	Check(direct->types == native->GetTypes(), sql, "types differ");
	auto got = Rows([&]() { return direct->Next(); });
	auto want = Rows([&]() { return native->Fetch(); });
	Check(got == want, sql, "\n" + got + "instead of\n" + want);
}

//! `for_good`: the statement can never run directly, as opposed to this one request.
void StepsAside(Connection &con, const string &sql, bool for_good, const Parameters &parameters = Parameters()) {
	bool applicable;
	Check(!Direct(con, sql, parameters, applicable), sql, "ran directly");
	Check(applicable != for_good, sql, "wrong lasting verdict");
}

Parameters Id(Value value) {
	Parameters parameters;
	parameters[Identifier("id")] = BoundParameterData(std::move(value));
	return parameters;
}

void Run(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	Check(!result->HasError(), sql, result->HasError() ? result->GetError() : "");
}

//! Lookups through an index: the rows, their order and their visibility are DuckDB's.
void TestLookups() {
	DuckDB db(nullptr);
	Connection con(db);
	Run(con, "CREATE TABLE items (id INTEGER PRIMARY KEY, name VARCHAR, owner BIGINT, price DECIMAL(9, 2), "
	         "tags VARCHAR[], twice INTEGER GENERATED ALWAYS AS (id * 2), code VARCHAR)");
	Run(con, "INSERT INTO items SELECT i, 'item number ' || i, i % 1000, i / 7, ['a', NULL, i::VARCHAR], "
	         "CASE WHEN i % 10 = 0 THEN NULL ELSE 'c' || (i % 5000) END FROM range(20000) r(i)");
	Run(con, "CREATE INDEX items_owner ON items (owner)");
	Run(con, "CREATE INDEX items_code ON items (code)");
	Run(con, "CREATE VIEW items_view AS SELECT * FROM items");
	Run(con, "CREATE TABLE plain AS FROM items");

	const vector<string> lookups = {
	    "SELECT * FROM items WHERE id = $id",
	    "FROM items WHERE $id = id",
	    "SELECT i.name, upper(i.name) AS big, i.price * 2, i.tags[3], i.twice FROM items AS i WHERE i.id = $id",
	    "SELECT 1 AS one FROM items WHERE id = $id",
	    "SELECT id FROM items WHERE id = $id AND name LIKE 'item%' AND price > 1",
	    "SELECT id FROM items WHERE id = $id AND name = 'another'",
	    "SELECT id FROM items WHERE id = $id AND owner = 5",
	    "SELECT id FROM items WHERE owner = 5 AND id = $id",
	    "SELECT id FROM items WHERE owner = $id",
	    "SELECT id, owner FROM items WHERE owner = $id AND id > 7000 LIMIT 3",
	    "SELECT id FROM items WHERE owner = $id LIMIT 0",
	    "SELECT id FROM items WHERE id = $id + 1",
	    "SELECT CASE WHEN price > 1 THEN name END AS n, {'id': id, 'tags': tags} AS o FROM items WHERE id = $id",
	};
	auto same_lookups = [&](Connection &reader) {
		for (auto &sql : lookups) {
			for (int32_t id : {5, 0, 19999, 20001, -1}) {
				Same(reader, sql, Id(Value::INTEGER(id)));
				Same(reader, sql, Id(Value::BIGINT(id)));
			}
			Same(reader, sql, Id(Value::UTINYINT(5)));
		}
		Same(reader, "SELECT id FROM items WHERE code = $id", Id(Value("c42")));
		Same(reader, "SELECT id FROM items WHERE code = $id", Id(Value("")));
		Same(reader, "SELECT id FROM items WHERE id = $id::INTEGER", Id(Value("42")));
	};
	same_lookups(con);

	// Deleted, updated and moved rows, the transaction's own, and what others must not see yet.
	Connection writer(db);
	Run(writer, "BEGIN");
	for (auto sql :
	     {"DELETE FROM items WHERE id = 5", "UPDATE items SET name = 'changed' WHERE id = 1005",
	      "UPDATE items SET owner = 5, id = 30000 WHERE id = 6", "UPDATE items SET code = 'c42' WHERE id = 7",
	      "INSERT INTO items VALUES (20001, 'new', 5, 1, NULL, 'c42'), (5, 'again', 5, 1, NULL, 'c42')"}) {
		Run(writer, sql);
	}
	same_lookups(writer);
	same_lookups(con);
	Run(con, "BEGIN");
	Same(con, "SELECT * FROM items WHERE id = 5");
	Run(writer, "COMMIT");
	same_lookups(con);
	Run(con, "COMMIT");
	same_lookups(con);
	Run(con, "CHECKPOINT");
	same_lookups(con);

	// More matches than the index is worth, or a value that no index holds: this request goes to DuckDB.
	Run(con, "CREATE TABLE skewed AS SELECT 1 AS k, i FROM range(50000) r(i) UNION ALL SELECT 2, 1");
	Run(con, "CREATE INDEX skewed_k ON skewed (k)");
	StepsAside(con, "SELECT i FROM skewed WHERE k = $id", false, Id(Value::INTEGER(1)));
	Same(con, "SELECT i FROM skewed WHERE k = $id", Id(Value::INTEGER(2)));
	StepsAside(con, "SELECT id FROM items WHERE id = $id", false, Id(Value(LogicalType::INTEGER)));
	StepsAside(con, "SELECT id FROM items WHERE id = $id", false, Id(Value::BIGINT(5000000000)));
	StepsAside(con, "SELECT id FROM items WHERE id = $id::INTEGER", false, Id(Value("x")));
	StepsAside(con, "SELECT 1 // (id - 5), name::INTEGER FROM items WHERE id = 7", false);

	for (auto sql : {"SELECT id FROM plain WHERE id = 5",
	                 "SELECT id FROM items",
	                 "SELECT id FROM items WHERE id > 5",
	                 "SELECT id FROM items WHERE name = 'x'",
	                 "SELECT id FROM items WHERE id = owner",
	                 "SELECT id FROM items WHERE id = 5 OR owner = 5",
	                 "SELECT count(*) FROM items WHERE id = 5",
	                 "SELECT id FROM items WHERE id = 5 ORDER BY id",
	                 "SELECT id FROM items WHERE id = 5 LIMIT 1 OFFSET 1",
	                 "SELECT id FROM items WHERE id = 5 LIMIT 50%",
	                 "SELECT DISTINCT id FROM items WHERE id = 5",
	                 "SELECT id FROM items WHERE owner = 5 GROUP BY id",
	                 "SELECT id FROM items WHERE id = (SELECT 5)",
	                 "SELECT id, (SELECT max(k) FROM skewed) FROM items WHERE id = 5",
	                 "SELECT rowid FROM items WHERE id = 5",
	                 "SELECT id FROM items_view WHERE id = 5",
	                 "SELECT id FROM items TABLESAMPLE 10% WHERE id = 5",
	                 "SELECT current_query() FROM items WHERE id = 5",
	                 "SELECT id FROM items WHERE id = 5 AND current_query() <> ''",
	                 "SELECT id FROM items WHERE id = random()",
	                 "SELECT unnest(tags) FROM items WHERE id = 5",
	                 "SELECT a.id FROM items a, items b WHERE a.id = 5",
	                 "SELECT * FROM range(5) t(id) WHERE id = 3",
	                 "SELECT max(id) OVER () FROM items WHERE id = 5"}) {
		StepsAside(con, sql, true);
	}
}

//! A database opened from disk binds its indexes on first use.
void TestReopened() {
	const string path = "quackapi_direct_select_test.db";
	std::remove(path.c_str());
	{
		DuckDB db(path);
		Connection con(db);
		Run(con, "CREATE TABLE items AS SELECT i::INTEGER AS id, 'n' || i AS name FROM range(5000) r(i)");
		Run(con, "CREATE UNIQUE INDEX items_id ON items (id)");
	}
	{
		DuckDB db(path);
		Connection con(db);
		Same(con, "SELECT * FROM items WHERE id = 4321");
	}
	std::remove(path.c_str());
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
		auto row = clock->Next();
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

	// One transaction can span the steps of a request, and never outlives it.
	Connection request(db);
	{
		QuackapiRequestTransaction transaction;
		transaction.Begin(request);
		bool ran;
		Check(Direct(request, "SELECT now()", {}, ran) != nullptr, "transaction", "did not run directly");
		Check(!Direct(request, "SELECT 'x'::INTEGER", {}, ran), "transaction", "ran directly");
		Check(request.HasActiveTransaction(), "transaction", "ended by a direct statement");
		transaction.Commit();
		Check(!request.HasActiveTransaction(), "transaction", "not committed");
		transaction.Begin(request);
	}
	Check(!request.HasActiveTransaction(), "transaction", "left open");
	{
		QuackapiRequestTransaction transaction;
		transaction.Begin(request);
		Same(request, "SELECT now() AS n");
		Check(!request.HasActiveTransaction(), "transaction", "outlived a query");
	}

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
	Run(with_optimizer, "CREATE TABLE t (id INTEGER PRIMARY KEY)");
	Run(with_optimizer, "INSERT INTO t VALUES (1), (2)");
	Same(with_optimizer, "SELECT id FROM t WHERE id = 2");
	PlannerExtension planner;
	planner.post_bind_function = [](PlannerExtensionInput &, BoundStatement &) {
		throw PermissionException("not allowed");
	};
	PlannerExtension::Register(config, planner);
	Connection with_planner(extended);
	StepsAside(with_planner, "SELECT 'world' AS msg", false);

	TestLookups();
	TestReopened();

	if (failures == 0) {
		std::cout << "direct select matches DuckDB\n";
	}
	return failures == 0 ? 0 : 1;
}
