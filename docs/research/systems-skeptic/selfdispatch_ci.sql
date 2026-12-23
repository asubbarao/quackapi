-- Self-dispatch with real shellfs. Runs on GitHub Actions (workflow "Research skeptic"),
-- because the extension hosts are blocked in the environment the rest of this folder was measured in.
-- Run:  WORK=$PWD/work duckdb -bail < selfdispatch_ci.sql
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm WITH PREFIX 'https://duckdb-extensions.query.farm';
INSTALL quackapi FROM community; LOAD quackapi;
INSTALL shellfs FROM query_farm; LOAD shellfs FROM query_farm;
-- hostfs has no published linux_amd64 build for DuckDB 2.0.1 (404 from community), so the walk below uses glob().
CREATE MACRO quote_literal(s) AS chr(39) || replace(s, chr(39), chr(39) || chr(39)) || chr(39);
.timer on

.print == A. Make a mixed tree: 400 files of five types, written by one statement (one dispatch per file)
SELECT list_transform(array_agg(quackapi_selfdispatch(format('SELECT * FROM read_csv({}, header := false)', quote_literal('mkdir -p ' || getenv('WORK') || '/d' || d || ' && echo ok |')))), lambda r: r.status) AS mkdirs FROM range(8) t(d);
WITH files AS (
    SELECT i, ['csv', 'tsv', 'json', 'md', 'bin'][1 + i % 5] AS kind, getenv('WORK') || '/d' || (i % 8) || '/f' || i AS stem FROM range(400) t(i)
), stmts AS (
    SELECT *, CASE kind
        WHEN 'csv'  THEN format('COPY (SELECT r AS id, {} AS src FROM range(50) t(r)) TO {} (HEADER)', i, quote_literal(stem || '.csv'))
        WHEN 'tsv'  THEN format('COPY (SELECT r AS id, {} AS src FROM range(50) t(r)) TO {} (HEADER, DELIMITER ''\t'')', i, quote_literal(stem || '.tsv'))
        WHEN 'json' THEN format('COPY (SELECT r AS id, {} AS src FROM range(50) t(r)) TO {} (FORMAT json)', i, quote_literal(stem || '.json'))
        WHEN 'md'   THEN format('COPY (SELECT ''# file {}'' AS line) TO {} (FORMAT csv, HEADER false)', i, quote_literal(stem || '.md'))
        ELSE             format('COPY (SELECT {} AS n) TO {} (FORMAT parquet)', i, quote_literal(stem || '.bin')) END AS executable_sql
    FROM files
), wrote AS (SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM stmts)
SELECT len(receipts) AS files, list_count(list_filter(receipts, lambda r: r.status = 200)) AS ok,
       list_filter(receipts, lambda r: r.status <> 200)[1].body AS first_error FROM wrote;

.print == B. Walk the tree with glob(), pick a reader per file with CASE, dispatch one read per path
CREATE TABLE walked AS
WITH paths AS (
    SELECT file AS path, split_part(parse_filename(file), '.', -1) AS ext FROM glob(getenv('WORK') || '/**/f*')
), stmts AS (
    SELECT *, CASE ext
        WHEN 'csv'  THEN format('SELECT count(*) AS n, sum(id) AS s FROM read_csv({})', quote_literal(path))
        WHEN 'tsv'  THEN format('SELECT count(*) AS n, sum(id) AS s FROM read_csv({}, delim := ''\t'')', quote_literal(path))
        WHEN 'json' THEN format('SELECT count(*) AS n, sum(id) AS s FROM read_json({})', quote_literal(path))
        WHEN 'md'   THEN format('SELECT 1 AS n, length(content) AS s FROM read_text({})', quote_literal(path))
        ELSE             format('SELECT 1 AS n, octet_length(content) AS s FROM read_blob({})', quote_literal(path)) END AS executable_sql
    FROM paths
), dispatched AS (SELECT *, array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM stmts GROUP BY ALL)
SELECT ext, path, receipt.status, receipt.rows[1].n::BIGINT AS n, receipt.rows[1].s::BIGINT AS s, receipt.error
FROM dispatched CROSS JOIN UNNEST(receipts) AS t(receipt);
SELECT ext, count(*) AS files, count(*) FILTER (WHERE status = 200) AS ok, sum(n) AS rows_read FROM walked GROUP BY ext ORDER BY ext;

.print == C. Shell fan-out: 32 commands that each sleep 0.5 s. Serial would be 16 s.
WITH cmds AS (SELECT i, format('SELECT * FROM read_csv({}, header := false, columns := {{''out'': ''VARCHAR''}})', quote_literal('sleep 0.5 && echo done-' || i || ' |')) AS executable_sql FROM range(32) t(i)),
ran AS (SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM cmds)
SELECT len(receipts) AS commands, list_count(list_filter(receipts, lambda r: r.status = 200)) AS ok, current_setting('threads') AS threads FROM ran;

.print == C2. The same 32 commands after SET threads = 32 (dispatch concurrency follows the threads setting)
SET threads = 32;
WITH cmds AS (SELECT i, format('SELECT * FROM read_csv({}, header := false, columns := {{''out'': ''VARCHAR''}})', quote_literal('sleep 0.5 && echo done-' || i || ' |')) AS executable_sql FROM range(32) t(i)),
ran AS (SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM cmds)
SELECT len(receipts) AS commands, list_count(list_filter(receipts, lambda r: r.status = 200)) AS ok, current_setting('threads') AS threads FROM ran;
RESET threads;

.print == D. One statement: write a file, chmod it, run Python on it, read the answer back as rows, drop nothing on disk by hand
WITH plan AS (SELECT getenv('WORK') || '/report.csv' AS path),
written AS (SELECT *, quackapi_selfdispatch(format('COPY (SELECT ext, count(*) AS files FROM walked GROUP BY ext) TO {} (HEADER)', quote_literal(path))) AS w FROM plan),
shelled AS (SELECT *, quackapi_selfdispatch(format('SELECT * FROM read_csv({}, header := false, columns := {{''line'': ''VARCHAR''}})',
    quote_literal('chmod 640 ' || path || ' && stat -c %a ' || path || ' && python3 -c "import csv,sys; print(sum(int(r[1]) for r in list(csv.reader(open(sys.argv[1])))[1:]))" ' || path || ' |'))) AS s
    FROM written WHERE w.status = 200)
SELECT w.status AS wrote, w.body AS wrote_body, s.status AS shelled, s.rows[1].line::VARCHAR AS mode, s.rows[2].line::VARCHAR AS python_sum, s.error FROM written LEFT JOIN shelled USING (path);

.print == E. Cost of a shell route and a Python shell route, served over HTTP (50 requests each, one client)
CREATE ROUTE plain GET '/plain' AS SELECT 'ok' AS out;
CREATE ROUTE sh GET '/sh' AS SELECT * FROM read_csv('echo ok |', header := false, columns := {'out': 'VARCHAR'});
CREATE ROUTE py GET '/py' AS SELECT * FROM read_csv('python3 -c "print(1)" |', header := false, columns := {'out': 'VARCHAR'});
CREATE ROUTE inj GET '/inj' PARAM name VARCHAR AS SELECT * FROM read_csv('echo hello ' || $name || ' |', header := false, columns := {'out': 'VARCHAR'});
SELECT * FROM quackapi_serve(8000, access_log := false);
