-- The whole comparison in one query: log the run, start the servers, send each the same calls, copy the rows to Parquet.
-- Pick what runs in the first two CTEs. Safe to run again: servers restart, and a call with the same RUN_ID, test, server
-- and repeat replaces its own row. Every statement it sends ends up in `dispatches`, with its status and error.
INSERT INTO dispatches BY NAME
WITH picked_tests AS (
    SELECT * FROM tests
    WHERE kind = 'speed'                        -- kinds: speed, long, answer; one test on every server: WHERE test = 'json' AND connections = 32
), picked_servers AS (
    SELECT * FROM servers
    WHERE kind = 'compare' AND server IN ('quackapi', 'fastapi', 'fastapi async')
), run_logged AS MATERIALIZED (                 -- first step: the run, its machine and its versions
    SELECT run_id, rig_dir, executable_sql, array_agg(quackapi_selfdispatch(executable_sql)) AS receipts
    FROM (SELECT *, tera_render('run.tera', s::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql FROM settings s) GROUP BY ALL
), started AS MATERIALIZED (                    -- second step: a clean start of each picked server
    SELECT s.run_id, backend, server, s.executable_sql, array_agg(quackapi_selfdispatch(s.executable_sql)) AS receipts
    FROM run_logged CROSS JOIN UNNEST(receipts) AS u(receipt)
    CROSS JOIN server_starts s SEMI JOIN picked_servers USING (backend, server)
    WHERE receipt.status = 200 GROUP BY ALL
), calls_in_order AS (                          -- third step: every picked test on every port; the order changes per repeat
    SELECT p.run_id, backend, server, test, connections, repeat_no, p, row_number() OVER (ORDER BY repeat_no, hash(test, connections, backend), hash(server, repeat_no)) AS step_no
    FROM (SELECT backend, server FROM started CROSS JOIN UNNEST(receipts) AS u(receipt) WHERE receipt.rows[1].ready::BOOLEAN) ready_servers
    JOIN planned_calls p USING (backend, server) SEMI JOIN picked_tests USING (test, connections)
), statements AS (                              -- two statements per call: say that it starts, then make it
    SELECT c.* EXCLUDE (p), s.step, tera_render(s.template, p::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
    FROM calls_in_order c CROSS JOIN UNNEST([{step: 'call start', template: 'call_start.tera'}, {step: 'call', template: 'call.tera'}]) WITH ORDINALITY AS u(s, place)
    ORDER BY step_no, place
), called AS MATERIALIZED (
    SELECT array_agg({call: c, receipt: quackapi_selfdispatch(executable_sql)}) AS receipts FROM statements c
), copies AS (                                  -- fourth step: the rows of this run as Parquet
    SELECT run_id, unnest(['runs', 'server_log', 'measurements', 'calls', 'comparison']) AS step_table, len(called.receipts) AS calls_made,
           concat('COPY (FROM ', step_table, ' WHERE run_id = ''', run_id, ''') TO ''', rig_dir, '/', step_table,
                  ''' (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE)') AS executable_sql
    FROM run_logged CROSS JOIN called
), copied AS MATERIALIZED (
    SELECT run_id, executable_sql, array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM copies GROUP BY ALL
)
SELECT run_id, 'run' AS step, receipt.status, coalesce(receipt.error, CASE WHEN receipt.status <> 200 THEN receipt.body END) AS error, executable_sql FROM run_logged CROSS JOIN UNNEST(receipts) AS u(receipt)
UNION ALL BY NAME
SELECT run_id, 'start' AS step, backend, server, receipt.status, coalesce(receipt.error, CASE WHEN receipt.status <> 200 THEN receipt.body END) AS error, executable_sql FROM started CROSS JOIN UNNEST(receipts) AS u(receipt)
UNION ALL BY NAME
SELECT UNNEST(r.call), r.receipt.status, coalesce(r.receipt.error, CASE WHEN r.receipt.status <> 200 THEN r.receipt.body END) AS error FROM called CROSS JOIN UNNEST(receipts) AS u(r)
UNION ALL BY NAME
SELECT run_id, 'copy' AS step, receipt.status, coalesce(receipt.error, CASE WHEN receipt.status <> 200 THEN receipt.body END) AS error, executable_sql FROM copied CROSS JOIN UNNEST(receipts) AS u(receipt);

-- The answer for the run that just finished, and anything that went wrong in it.
WITH latest AS (SELECT max_by(run_id, started_at) AS run_id FROM runs) SELECT comparison.* FROM comparison SEMI JOIN latest USING (run_id);
WITH latest AS (SELECT max_by(run_id, started_at) AS run_id FROM runs) SELECT problems.* FROM problems SEMI JOIN latest USING (run_id);
