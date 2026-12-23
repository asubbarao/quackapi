-- Four self-dispatch patterns as service building blocks. Each is one statement.
-- Run:  APP_DIR=$PWD duckdb -bail < patterns.sql
INSTALL quackapi FROM community;
LOAD quackapi;
CREATE MACRO quote_literal(s) AS chr(39) || replace(s, chr(39), chr(39) || chr(39)) || chr(39);

.print == 1. Ordered procedural steps, every step a self-dispatch: UNNEST ... WITH ORDINALITY gives the order,
-- array_agg(selfdispatch(sql) ORDER BY idx) runs them, CROSS JOIN UNNEST reads the receipts.
-- Dispatch is parallel by default (up to 256 tasks), so dependent steps need this one setting to run in row order.
SET quackapi_selfdispatch_max_threads = 0;
WITH steps AS (
    SELECT step.executable_sql, step.idx
    FROM UNNEST([
        'CREATE TABLE ordered_scratch (id INTEGER)',
        'ALTER TABLE ordered_scratch ADD COLUMN label VARCHAR',
        'ALTER TABLE ordered_scratch ADD COLUMN amount DOUBLE',
        'INSERT INTO ordered_scratch SELECT i, ''row '' || i, i * 1.5 FROM range(3) r(i)',
        'SELECT count(*) AS n, sum(amount) AS total FROM ordered_scratch',
        'DROP TABLE ordered_scratch'
    ]) WITH ORDINALITY AS step(executable_sql, idx)
), dispatched AS (
    SELECT array_agg({idx: idx, receipt: quackapi_selfdispatch(executable_sql)} ORDER BY idx) AS receipts FROM steps
)
SELECT r.idx, r.receipt.status, r.receipt.rows FROM dispatched CROSS JOIN UNNEST(receipts) AS t(r);
RESET quackapi_selfdispatch_max_threads;

.print == 1a. The same without the setting: a recursive CTE runs one step per iteration
-- and takes the next step only if the one before answered 200. The source rows are out of order on purpose.
WITH RECURSIVE steps(step, executable_sql) AS (VALUES
    (4, 'INSERT INTO scratch SELECT i, ''row '' || i, i * 1.5 FROM range(3) r(i)'),
    (2, 'ALTER TABLE scratch ADD COLUMN label VARCHAR'),
    (5, 'SELECT count(*) AS n, sum(amount) AS total FROM scratch'),
    (1, 'CREATE TABLE scratch (id INTEGER)'),
    (3, 'ALTER TABLE scratch ADD COLUMN amount DOUBLE'),
    (6, 'DROP TABLE scratch')
), walk(step, receipt) AS (
    SELECT 0, NULL::STRUCT(status INTEGER, "rows" VARIANT[])
    UNION ALL
    SELECT s.step, (SELECT {status: r.status, "rows": r.rows} FROM (SELECT quackapi_selfdispatch(s.executable_sql) AS r))
    FROM walk w JOIN steps s ON s.step = w.step + 1
    WHERE w.step = 0 OR w.receipt.status = 200
)
SELECT step, receipt.status, receipt.rows FROM walk WHERE step > 0 ORDER BY step;

.print == 1b. At the default setting the rows of one array are dispatched in parallel, so dependent steps race
WITH steps(step, executable_sql) AS (VALUES
    (1, 'CREATE TABLE scratch2 (id INTEGER)'), (2, 'ALTER TABLE scratch2 ADD COLUMN label VARCHAR'),
    (3, 'ALTER TABLE scratch2 ADD COLUMN amount DOUBLE'), (4, 'DROP TABLE scratch2')
)
SELECT list_transform(array_agg(quackapi_selfdispatch(executable_sql) ORDER BY step), lambda r: r.status) AS statuses FROM steps;
DROP TABLE IF EXISTS scratch2;

.print == 2. Sequential DDL across CTEs: each stage is built from the receipts of the one before
WITH made AS MATERIALIZED (
    SELECT quackapi_selfdispatch('CREATE TABLE staged AS SELECT i AS id FROM range(1000) r(i); ALTER TABLE staged ADD COLUMN bucket INTEGER; UPDATE staged SET bucket = id % 4; SELECT count(*) AS n FROM staged') AS r
), queried AS MATERIALIZED (
    SELECT quackapi_selfdispatch('SELECT bucket, count(*) AS n FROM staged GROUP BY bucket ORDER BY bucket') AS r FROM made WHERE made.r.status = 200
), dropped AS MATERIALIZED (
    SELECT queried.r AS answer, quackapi_selfdispatch('DROP TABLE staged') AS r FROM queried
)
SELECT answer.rows AS buckets, r.status AS drop_status, (SELECT count(*) FROM duckdb_tables() WHERE table_name = 'staged') AS tables_left FROM dropped;

.print == 3. Walk a folder and read every file with the reader its type needs, chosen by CASE
WITH files AS (
    SELECT file AS path, lower(regexp_extract(file, '\.([^./]+)$', 1)) AS ext FROM glob(getenv('APP_DIR') || '/**')
), statements AS (
    SELECT *, CASE ext
        WHEN 'csv'  THEN format('SELECT * FROM read_csv({})', quote_literal(path))
        WHEN 'ssv'  THEN format('SELECT * FROM read_csv({}, delim := '';'', header := true)', quote_literal(path))
        WHEN 'json' THEN format('SELECT * FROM read_json({})', quote_literal(path))
        WHEN 'md'   THEN format('SELECT content FROM read_text({})', quote_literal(path))
        ELSE             format('SELECT size, md5(content) AS md5 FROM read_blob({})', quote_literal(path))
    END AS executable_sql FROM files
), dispatched AS (
    SELECT *, quackapi_selfdispatch(executable_sql) AS receipt FROM statements
)
SELECT parse_filename(path) AS file, receipt.status, len(receipt.rows) AS row_count,
       list_transform(receipt.columns, lambda c: c.name || ' ' || c.type::VARCHAR) AS columns, receipt.rows[1] AS first_row
FROM dispatched ORDER BY file;

.print == 4. Parallel fan-out: 16 independent heavy queries, then the same work one after another
.timer on
SELECT count(*) AS finished, sum(r.rows[1].n::BIGINT) AS total
FROM (SELECT quackapi_selfdispatch(format('SELECT count(*) AS n FROM range(150000000) t(i) WHERE (i * {}) % 7 = 3', k)) AS r FROM range(1, 17) g(k));
SET threads = 1;
SELECT count(*) AS finished, sum(r.rows[1].n::BIGINT) AS total
FROM (SELECT quackapi_selfdispatch(format('SELECT count(*) AS n FROM range(150000000) t(i) WHERE (i * {}) % 7 = 3', k)) AS r FROM range(1, 17) g(k));
