-- One statement, no semicolon until the end: introspection, network, shell, DDL and DML in transactions,
-- file writes, chmod, Python and a final join. Every step reads the rows of the step before it.
CREATE ROUTE program GET '/program' AS
WITH source AS MATERIALIZED (                                   -- 1. the catalog
    SELECT table_name, column_count FROM duckdb_tables() WHERE table_name = 'items'
), folder AS MATERIALIZED (                                     -- 2. shell
    SELECT quackapi_selfdispatch('FROM read_text(''mkdir -p /tmp/program && rm -f /tmp/program/* && echo ready |'')') AS r
), prices AS MATERIALIZED (                                     -- 3. ten network calls at once
    SELECT i, (quackapi_post('http://127.0.0.1:8650/price/' || i, to_json({n: i})::VARCHAR).body::JSON ->> 'price')::INTEGER AS price
    FROM range(10) t(i)
), made AS MATERIALIZED (                                       -- 4. ten transactions of generated DDL and DML
    SELECT array_agg({i: i, price: price, r: quackapi_selfdispatch(format(
        'BEGIN; CREATE OR REPLACE TABLE part_{0} AS SELECT id, name, price FROM {1} WHERE id % 1000 = {0}; ' ||
        'UPDATE part_{0} SET price = price + {2}; COMMIT; SELECT count(*) AS n FROM part_{0}', i, table_name, price))}) AS parts
    FROM prices, source, folder WHERE folder.r.status = 200
), written AS MATERIALIZED (                                    -- 5. write each new table to a file and change its mode
    SELECT array_agg({i: p.i, n: p.r.rows[1].n::BIGINT, r: quackapi_selfdispatch(format(
        'COPY part_{0} TO ''/tmp/program/{0}.csv''; ' ||
        'SELECT mode FROM read_csv(''chmod 640 /tmp/program/{0}.csv && stat -c %a /tmp/program/{0}.csv |'', header := false, columns := {{''mode'': ''VARCHAR''}})', p.i))}) AS files
    FROM made, unnest(parts) AS u(p)
), scored AS MATERIALIZED (                                     -- 6. Python reads the files the statement just wrote
    SELECT quackapi_selfdispatch(
        'FROM read_csv(''python3 /tmp/count_lines.py |'', ' ||
        'header := false, columns := {''i'': ''BIGINT'', ''lines'': ''BIGINT''})') AS r
    FROM written WHERE len(files) = 10
)
SELECT f.i, f.n AS table_rows, f.r.rows[1].mode::VARCHAR AS mode, s.lines AS python_lines, g.bytes
FROM written, unnest(files) AS u(f)
JOIN (SELECT x.i::BIGINT AS i, x.lines::BIGINT AS lines FROM scored, unnest(scored.r.rows) AS v(x)) s ON s.i = f.i
JOIN (SELECT r FROM (SELECT quackapi_selfdispatch('SELECT parse_filename(filename, true)::BIGINT AS i, size AS bytes FROM read_blob(''/tmp/program/*'')') AS r FROM scored)) insp ON true  -- 7. look at the file system
JOIN LATERAL (SELECT y.i::BIGINT AS i, y.bytes::BIGINT AS bytes FROM unnest(insp.r.rows) AS w(y)) g ON g.i = f.i
ORDER BY f.i;
