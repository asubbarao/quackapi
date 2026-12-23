-- Runs the matrix: rows -> Tera -> self-dispatch -> receipts. Every shell command is a column, and the
-- command, its receipt and its source row stay side by side in the `steps` table.
-- Steps must not overlap, so the array is dispatched on one thread, in list order (report.sql checks it).
SET threads = 1;
SET quackapi_selfdispatch_max_threads = 0;
SET quackapi_query_timeout_ms = 28800000;

CREATE OR REPLACE TABLE steps AS
WITH blocks AS (                    -- one server lifetime: a stack in one repeat, in an order that changes per repeat
    SELECT e.* EXCLUDE (matrix), e.matrix AS bench_matrix, s.* EXCLUDE (matrix), repeat_no,
           row_number() OVER (ORDER BY repeat_no, track, hash(stack, repeat_no)) AS block_no,
           concat('http://127.0.0.1:', port) AS base_url,
           concat(run_dir, '/', track, '-', stack) AS state_path,
           concat('$(cat ', state_path, '.pid)') AS server_pid,
           ['curl', '-sS', '--max-time 60'] AS curl_base
    FROM bench_env e
    JOIN stacks s ON list_contains(s.matrix, e.matrix)
    CROSS JOIN UNNEST(range(1, e.repeats + 1)) AS r(repeat_no)
), servers AS (                     -- how each framework starts, as words
    SELECT *,
           CASE framework
           WHEN 'quackapi' THEN [
               CASE preload WHEN 'jemalloc' THEN concat('env LD_PRELOAD=', jemalloc) ELSE '' END,
               CASE build WHEN 'draft' THEN duckdb_draft_bin ELSE duckdb_bin END, '-unsigned -batch -no-agent -init /dev/null', ':memory:',
               '-cmd "LOAD quackapi"',
               concat('-cmd "SET threads = ', duckdb_threads, '"'),
               CASE backend
                   WHEN 'duckdb' THEN concat('-cmd "ATTACH ''', bench_db, ''' AS bench (READ_ONLY)"')
                   ELSE concat('-cmd "LOAD ', load_postgres, '" -cmd "SET pg_pool_max_connections = ', threads,
                               '" -cmd "SET pg_pool_health_check_query = ''''" -cmd "ATTACH ''', pg_dsn, ''' AS bench (TYPE postgres)"') END,
               array_to_string(list_transform(route_files, lambda f: concat('-f ', f)), ' '),
               concat('-c "FROM quackapi_serve(', port, ', worker_threads := ', threads, ', access_log := false, block := true', serve_options, ')"')]
           ELSE [
               'env', concat('BACKEND=', backend), concat('BENCH_DB=', bench_db), concat('PG_DSN=', pg_dsn),
               concat('THREADS=', threads), concat('POOL=', threads), concat('DUCKDB_THREADS=', duckdb_threads),
               python_bin, '-m uvicorn fastapi_app:app --host 127.0.0.1 --no-access-log --log-level warning',
               concat('--port ', port), concat('--workers ', workers)] END AS server_words
    FROM blocks
), cells AS (
    SELECT s.*, w.* EXCLUDE (matrix, connections), c.connections,
           row_number() OVER (PARTITION BY block_no ORDER BY hash(workload, c.connections, repeat_no)) AS cell_no,
           concat(run_dir, '/raw/', track, '-', stack, '-', list_aggregate(string_split_regex(workload, '[^a-z0-9]+'), 'string_agg', '_'), '-c', c.connections, '-r', repeat_no, '.json') AS raw_path,
           [concat('taskset -c ', load_cpus), oha_bin, '--no-tui --output-format json --disable-compression -w -t 60s',
            concat('--worker-threads ', len(string_split(load_cpus, ','))), concat('-c ', c.connections),
            CASE WHEN rate IS NOT NULL THEN concat('--latency-correction -q ', rate) ELSE '' END] AS load_base,
           [CASE WHEN body IS NOT NULL THEN concat('-m POST -T application/json -d ', concat('''', body, '''')) ELSE '-m GET' END,
            CASE WHEN workload = 'secure' THEN '-H ''X-API-Key: bench-secret''' ELSE '' END,
            '--rand-regex-url', concat('''', base_url, target, '''')] AS request_words
    FROM servers s
    JOIN workloads w ON list_contains(w.matrix, s.bench_matrix)
    CROSS JOIN UNNEST(CASE s.bench_matrix WHEN 'main' THEN w.connections ELSE [32] END) AS c(connections)
    WHERE CASE WHEN workload = 'insert' THEN track = 'postgres' ELSE true END
), planned AS (
    SELECT block_no, 0 AS cell_no, 1 AS part, 'boot' AS kind, track, stack, repeat_no, NULL AS workload, NULL AS connections,
           NULL AS rate, NULL AS expected, NULL AS raw_path, 'read_text' AS reader, '' AS options,
           list_concat(['rm -f', concat(state_path, '.pid;'),
                        concat('setsid --fork sh -c ''echo $$ > ', state_path, '.pid; exec "$@"'' sh taskset -c ', server_cpus)],
                       server_words,
                       [concat('> ', state_path, '.log 2>&1 < /dev/null; sleep 2;')],
                       curl_base, ['--retry 60 --retry-delay 1 --retry-all-errors', concat(base_url, '/json')]) AS words
    FROM servers
    UNION ALL BY NAME
    SELECT s.block_no, 0 AS cell_no, 2 AS part, 'contract' AS kind, track, stack, repeat_no, case_name AS workload,
           'read_text' AS reader, '' AS options,
           list_concat(curl_base,
                       ['-w ''\n%{http_code}'''],
                       [CASE WHEN body IS NOT NULL THEN concat('-H ''Content-Type: application/json'' -d ', concat('''', body, '''')) ELSE '' END,
                        CASE WHEN key IS NOT NULL THEN concat('-H ''X-API-Key: ', key, '''') ELSE '' END,
                        concat('''', base_url, target, '''')]) AS words
    FROM servers s CROSS JOIN contract_cases
    WHERE repeat_no = 1
    UNION ALL BY NAME
    SELECT block_no, cell_no, part, kind, track, stack, repeat_no, workload, connections, rate, expected, raw_path, reader, options, words
    FROM (SELECT *, UNNEST([
              {part: 1, kind: 'warmup', reader: 'read_json', options: '',
               words: list_concat(load_base, ['-z 2s'], request_words)},
              {part: 2, kind: 'cpu before', reader: 'read_text', options: '',
               words: ['pgrep -s', server_pid, '|', 'xargs -I{} cat /proc/{}/stat']},
              {part: 3, kind: 'load', reader: 'read_json',
               options: $o$, columns := {summary: 'STRUCT(total DOUBLE, requestsPerSec DOUBLE, slowest DOUBLE, sizePerRequest BIGINT)', latencyPercentiles: 'MAP(VARCHAR, DOUBLE)', statusCodeDistribution: 'MAP(VARCHAR, BIGINT)', errorDistribution: 'MAP(VARCHAR, BIGINT)'}$o$,
               words: list_concat(load_base, [concat('-z ', seconds_per_cell, 's')], request_words, ['|', 'tee', raw_path])},
              {part: 4, kind: 'cpu after', reader: 'read_text', options: '',
               words: ['pgrep -s', server_pid, '|', 'xargs -I{} cat /proc/{}/stat']}
          ], recursive := true) FROM cells)
    UNION ALL BY NAME
    SELECT block_no, 1000 AS cell_no, 1 AS part, 'stop' AS kind, track, stack, repeat_no, 'read_text' AS reader, '' AS options,
           ['pkill -TERM -s', concat(server_pid, ';'), concat('timeout 20 tail --pid=', server_pid, ' -f /dev/null'), '||', 'pkill -KILL -s', server_pid, ';', 'echo stopped'] AS words
    FROM servers
), rendered AS (
    SELECT * EXCLUDE (words, reader, options), row_number() OVER (ORDER BY block_no, cell_no, part, workload) AS step_no,
           tera_render('step.tera', p::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
    FROM planned AS p
), ordered AS (
    SELECT array_agg(r ORDER BY step_no) AS statements FROM rendered AS r
), dispatched AS (
    SELECT list_transform(statements, lambda s: {step: s, receipt: quackapi_selfdispatch(s.executable_sql)}) AS receipts FROM ordered
)
SELECT step.*, receipt.status AS status, receipt.error AS error, receipt.body AS body, receipt.rows AS rows
FROM (SELECT UNNEST(receipts, max_depth := 2) FROM dispatched);

SELECT kind, status, len(array_agg(step_no)) AS steps FROM steps GROUP BY ALL ORDER BY ALL;
