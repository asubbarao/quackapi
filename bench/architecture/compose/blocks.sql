-- 10 calls to a 0.3 s API
SELECT count(*) AS n FROM (SELECT quackapi_post('http://127.0.0.1:8650/a', '{}').status AS s FROM range(10)) WHERE s = 200;
-- 100 calls to a 0.3 s API
SELECT count(*) AS n FROM (SELECT quackapi_post('http://127.0.0.1:8650/a', '{}').status AS s FROM range(100)) WHERE s = 200;
-- 10 dispatched statements that each call a 0.3 s API
SELECT count(*) AS n FROM (SELECT quackapi_selfdispatch('SELECT status FROM quackapi_post(''http://127.0.0.1:8650/a'', ''{}'')').status AS s FROM range(10)) WHERE s = 200;
-- 10,000 small dispatched statements
SELECT count(*) AS n FROM (SELECT quackapi_selfdispatch('SELECT ' || i).status AS s FROM range(10000) t(i)) WHERE s = 200;
-- one statement that runs 100 other routes in process
SELECT count(*) AS n FROM (SELECT quackapi_selfdispatch('SELECT status FROM quackapi_request(''GET'', ''/items/' || i || ''')').rows[1].status::INTEGER AS s FROM range(100) t(i)) WHERE s = 200;
-- a transaction whose second insert fails, and the rows left behind
WITH d AS MATERIALIZED (SELECT quackapi_selfdispatch('CREATE OR REPLACE TABLE tx(x INTEGER CHECK (x < 10)); BEGIN; INSERT INTO tx VALUES (1); INSERT INTO tx VALUES (99); COMMIT').status AS s)
SELECT s AS status, quackapi_selfdispatch(CASE WHEN s > 0 THEN 'SELECT count(*) AS n FROM tx' END).rows[1].n::BIGINT AS rows_left FROM d;
-- three statements, the second one broken
SELECT list(quackapi_selfdispatch(CASE i WHEN 1 THEN 'SELECT nope' ELSE 'SELECT 1' END).status ORDER BY i) AS statuses FROM range(3) t(i);
-- 16 dispatched statements that each call a 0.3 s API
SELECT count(*) AS n FROM (SELECT quackapi_selfdispatch('SELECT status FROM quackapi_post(''http://127.0.0.1:8650/a'', ''{}'')').status AS s FROM range(16)) WHERE s = 200;
-- create, fill, alter, query and drop: one row each under array_agg(... ORDER BY)
WITH program(step, sql) AS (VALUES (1, 'CREATE TABLE st(a INTEGER)'), (2, 'INSERT INTO st SELECT range FROM range(100000)'), (3, 'ALTER TABLE st ADD COLUMN b INTEGER DEFAULT 7'), (4, 'SELECT count(*) AS n, sum(b) AS total FROM st'), (5, 'DROP TABLE st')),
done AS MATERIALIZED (SELECT array_agg(quackapi_selfdispatch(sql) ORDER BY step) AS receipts FROM program)
SELECT list(r.status ORDER BY step) AS statuses FROM done, unnest(receipts) WITH ORDINALITY AS t(r, step);
-- clean up after the previous case
SELECT quackapi_selfdispatch('DROP TABLE IF EXISTS st').status AS status;
-- the same five steps joined in order into one dispatch
WITH program(step, sql) AS (VALUES (1, 'CREATE TABLE st(a INTEGER)'), (2, 'INSERT INTO st SELECT range FROM range(100000)'), (3, 'ALTER TABLE st ADD COLUMN b INTEGER DEFAULT 7'), (4, 'CREATE TEMP TABLE answer AS SELECT count(*) AS n, sum(b)::BIGINT AS total FROM st'), (5, 'DROP TABLE st'), (6, 'FROM answer'))
SELECT r.status, r.rows[1].n::BIGINT AS n, r.rows[1].total::BIGINT AS total FROM (SELECT quackapi_selfdispatch(string_agg(sql, '; ' ORDER BY step)) AS r FROM program);
-- the same steps as a chain of CTEs, each reading the receipt before it
WITH made AS MATERIALIZED (SELECT quackapi_selfdispatch('CREATE TABLE st AS SELECT range AS a FROM range(100000)').status AS s),
altered AS MATERIALIZED (SELECT quackapi_selfdispatch(CASE WHEN s = 200 THEN 'ALTER TABLE st ADD COLUMN b INTEGER DEFAULT 7' END).status AS s FROM made),
asked AS MATERIALIZED (SELECT quackapi_selfdispatch(CASE WHEN s = 200 THEN 'SELECT count(*) AS n, sum(b)::BIGINT AS total FROM st' END).rows[1] AS answer FROM altered),
dropped AS MATERIALIZED (SELECT answer, quackapi_selfdispatch(CASE WHEN answer IS NOT NULL THEN 'DROP TABLE st' END).status AS s FROM asked)
SELECT answer.n::BIGINT AS n, answer.total::BIGINT AS total, s AS dropped FROM dropped;
-- DuckDB's own DDL inside a CTE
WITH x AS (CREATE TABLE native AS SELECT 1 AS a) SELECT * FROM x;
-- every file under /usr/share, each with the reader its type needs
WITH files AS (SELECT file, chr(39) || replace(file, chr(39), chr(39) || chr(39)) || chr(39) AS q FROM glob('/usr/share/**') WHERE regexp_matches(file, '\.(py|json|csv|txt|md)$')),
plan AS (SELECT regexp_extract(file, '[^.]+$') AS kind, CASE
  WHEN file LIKE '%.csv' THEN 'SELECT count(*) AS n FROM read_csv(' || q || ', ignore_errors := true, all_varchar := true)'
  WHEN file LIKE '%.json' THEN 'SELECT count(*) AS n FROM read_json_objects(' || q || ')'
  WHEN regexp_matches(file, '\.(py|md)$') THEN 'SELECT len(string_split(content, chr(10))) AS n FROM read_text(' || q || ')'
  ELSE 'SELECT size AS n FROM read_blob(' || q || ')' END AS sql FROM files),
done AS MATERIALIZED (SELECT array_agg({kind: kind, r: quackapi_selfdispatch(sql)}) AS receipts FROM plan)
SELECT d.kind, count(*) AS files, count(*) FILTER (d.r.status = 200) AS read_ok FROM done, unnest(receipts) AS t(d) GROUP BY ALL ORDER BY files DESC;
-- the five steps again, with dispatch set to one row at a time
SET GLOBAL quackapi_selfdispatch_max_threads = 0;
WITH steps AS (SELECT * FROM unnest(['CREATE TABLE st(a INTEGER)', 'INSERT INTO st SELECT range FROM range(100000)', 'ALTER TABLE st ADD COLUMN b INTEGER DEFAULT 7', 'SELECT count(*) AS n, sum(b) AS total FROM st', 'DROP TABLE st']) WITH ORDINALITY AS t(sql, step)),
done AS MATERIALIZED (SELECT array_agg(quackapi_selfdispatch(sql) ORDER BY step) AS receipts FROM steps)
SELECT list(r.status ORDER BY step) AS statuses FROM done, unnest(receipts) WITH ORDINALITY AS u(r, step);
