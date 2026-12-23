-- Where a server's time goes, in one query: log the run, start the servers, load each with a profiler attached, log the stacks.
-- Profiling slows a server down, so its rows go to `profiles`, never to `calls`, and are not compared with FastAPI.
-- Pick what runs in the first two CTEs. Safe to run again, like rig.sql.
INSERT INTO dispatches BY NAME
WITH picked_tests AS (
    SELECT * FROM tests
    WHERE kind = 'speed' AND connections = 32 AND rate IS NULL
), picked_servers AS (
    SELECT * FROM servers
    WHERE kind = 'compare' AND server = 'quackapi'
), profiler AS (
    SELECT getenv('PERF_BIN') AS perf_bin, 499 AS sample_hz,
           ['sendto', 'recvfrom', 'poll', 'epoll_wait', 'futex', 'getrandom', 'setsockopt', 'openat', 'read', 'write', 'mmap', 'munmap', 'madvise'] AS calls,
           array_to_string(list_transform(calls, lambda c: concat('syscalls:sys_enter_', c)), ',') AS syscalls
), run_logged AS MATERIALIZED (                 -- first step: the run, its machine and its versions
    SELECT run_id, rig_dir, executable_sql, array_agg(quackapi_selfdispatch(executable_sql)) AS receipts
    FROM (SELECT *, tera_render('run.tera', s::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql FROM settings s) GROUP BY ALL
), started AS MATERIALIZED (                    -- second step: a clean start of each picked server
    SELECT s.run_id, backend, server, s.executable_sql, array_agg(quackapi_selfdispatch(s.executable_sql)) AS receipts
    FROM run_logged CROSS JOIN UNNEST(receipts) AS u(receipt)
    CROSS JOIN server_starts s SEMI JOIN picked_servers USING (backend, server)
    WHERE receipt.status = 200 GROUP BY ALL
), loads AS (                                   -- third step: one profiled load per test and server, one at a time
    SELECT p.*, f.* EXCLUDE (calls), concat(state_path, '-', regexp_replace(test, '[^a-z0-9]+', '-', 'g'), '-', connections) AS call_path
    FROM (SELECT backend, server FROM started CROSS JOIN UNNEST(receipts) AS u(receipt) WHERE receipt.rows[1].ready::BOOLEAN) ready_servers
    JOIN planned_calls p USING (backend, server) SEMI JOIN picked_tests USING (test, connections)
    CROSS JOIN profiler f
    WHERE repeat_no = 1
), rendered AS (
    SELECT run_id, backend, server, test, connections, repeat_no, row_number() OVER (ORDER BY backend, server, test, connections) AS step_no,
           tera_render('profile.tera', l::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql,
           tera_render('stacks.tera', l::JSON, autoescape := false, template_path := 'templates/*.tera') AS stacks_sql
    FROM loads l ORDER BY step_no
), profiled AS MATERIALIZED (
    SELECT array_agg({load: r, receipt: quackapi_selfdispatch(executable_sql)}) AS receipts FROM rendered r
), stacked AS MATERIALIZED (                    -- fourth step: the stacks that each load left behind
    SELECT array_agg({load: p.load, receipt: quackapi_selfdispatch(p.load.stacks_sql)}) AS receipts
    FROM profiled CROSS JOIN UNNEST(receipts) AS u(p)
), copies AS (                                  -- fifth step: the rows of this run as Parquet
    SELECT run_id, unnest(['runs', 'server_log', 'profiles']) AS step_table, len(stacked.receipts) AS loads_made,
           concat('COPY (FROM ', step_table, ' WHERE run_id = ''', run_id, ''') TO ''', rig_dir, '/', step_table,
                  ''' (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE)') AS executable_sql
    FROM run_logged CROSS JOIN stacked
), copied AS MATERIALIZED (
    SELECT run_id, executable_sql, array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM copies GROUP BY ALL
), sent AS (
    SELECT run_id, 'run' AS step, executable_sql, receipt FROM run_logged CROSS JOIN UNNEST(receipts) AS u(receipt)
    UNION ALL BY NAME
    SELECT run_id, 'start' AS step, backend, server, executable_sql, receipt FROM started CROSS JOIN UNNEST(receipts) AS u(receipt)
    UNION ALL BY NAME
    SELECT 'profile' AS step, UNNEST(r.load), r.receipt AS receipt FROM profiled CROSS JOIN UNNEST(receipts) AS u(r)
    UNION ALL BY NAME
    SELECT 'profile stacks' AS step, UNNEST(r.load), r.receipt AS receipt FROM stacked CROSS JOIN UNNEST(receipts) AS u(r)
    UNION ALL BY NAME
    SELECT run_id, 'copy' AS step, executable_sql, receipt FROM copied CROSS JOIN UNNEST(receipts) AS u(receipt)
)
SELECT * EXCLUDE (receipt, stacks_sql, executable_sql), CASE step WHEN 'profile stacks' THEN stacks_sql ELSE executable_sql END AS executable_sql,
       receipt.status, coalesce(receipt.error, CASE WHEN receipt.status <> 200 THEN receipt.body END) AS error
FROM sent;

-- Where the time went in the run that just finished, and anything that went wrong in it.
WITH latest AS (SELECT max_by(run_id, started_at) AS run_id FROM runs)
SELECT backend, test, connections, server, round(rps) AS requests_per_s, round(times_unprofiled, 2) AS times_unprofiled,
       samples, sample_hz, all_correct, round(1000 * per_request['task-clock']) AS cpu_us_per_request
FROM profiled_loads SEMI JOIN latest USING (run_id) ORDER BY ALL;
WITH latest AS (SELECT max_by(run_id, started_at) AS run_id FROM runs)
PIVOT (SELECT l.* EXCLUDE (percent, memory_us) REPLACE (round(us_per_request, 1) AS us_per_request) FROM layer_time l SEMI JOIN latest USING (run_id))
ON layer USING sum(us_per_request) ORDER BY backend, test;
WITH latest AS (SELECT max_by(run_id, started_at) AS run_id FROM runs) SELECT problems.* FROM problems SEMI JOIN latest USING (run_id);
