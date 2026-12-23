-- The whole comparison in one query: start the servers, send each the same calls, save every call as Parquet, compare.
-- Pick what runs in the WHERE clauses of the first two CTEs. Safe to run again: servers restart, and a call with the
-- same RUN_ID, test, server and repeat replaces its own row.
WITH picked_tests AS (
    SELECT * FROM tests
    WHERE kind = 'speed'                        -- one test on every server: WHERE test = 'json' AND connections = 32
), picked_servers AS (
    SELECT * FROM servers
    WHERE backend IN ('duckdb', 'postgres') AND server IN ('quackapi', 'fastapi', 'fastapi async')
), start_commands AS (                          -- first step: a clean start of each server on the same cores
    SELECT p.*, s.*, concat('http://127.0.0.1:', port) AS url,
           [concat('mkdir -p ', rig_dir, '/calls;'),
            concat('if [ -s ', state_path, '.pid ]; then pkill -TERM -s "$(cat ', state_path, '.pid)" -f ', port, ';'),
            concat('timeout 20 tail --pid="$(cat ', state_path, '.pid)" -f /dev/null; fi;'),
            concat('setsid --fork sh -c ''echo $$ > ', state_path, '.pid; exec "$@"'' sh taskset -c ', server_cpus), array_to_string(start_words, ' '),
            concat('> ', state_path, '.log 2>&1 < /dev/null; sleep 1;'),
            concat(version_command, ' > ', state_path, '.version;'),
            concat('curl -s --max-time 60 --retry 20 --retry-delay 1 --retry-all-errors ', url, '/json')] AS words
    FROM picked_servers p CROSS JOIN settings s
), started AS MATERIALIZED (
    SELECT * EXCLUDE (words),
           array_agg(quackapi_selfdispatch(concat('SELECT content FROM read_text($src$', array_to_string(words, ' '), ' |$src$)'))) AS receipts
    FROM start_commands GROUP BY ALL
), calls AS (                                   -- second step: every test on every port, in an order that changes per repeat
    SELECT s.* EXCLUDE (receipts), t.* EXCLUDE (backends), repeat_no, start.receipt.status AS start_status,
           list_concat(CASE WHEN body IS NULL THEN [] ELSE ['-H ''Content-Type: application/json''', concat('-d ''', body, '''')] END,
                       CASE WHEN key IS NULL THEN [] ELSE [concat('-H ''X-API-Key: ', key, '''')] END) AS request_words,
           array_to_string(list_concat(['taskset -c', load_cpus, oha_bin, '--no-tui --output-format json --disable-compression -w -t 60s'],
               [concat('--worker-threads ', len(string_split(load_cpus, ','))), concat('-c ', connections), CASE WHEN body IS NULL THEN '-m GET' ELSE '-m POST' END],
               CASE WHEN rate IS NULL THEN [] ELSE [concat('--latency-correction -q ', rate)] END), ' ') AS load_command
    FROM started s CROSS JOIN UNNEST(receipts) AS start(receipt)
    JOIN picked_tests t ON list_contains(t.backends, s.backend)
    CROSS JOIN UNNEST(range(1, CASE t.kind WHEN 'speed' THEN repeats ELSE 1 END + 1)) AS r(repeat_no)
), rendered AS (
    SELECT run_id, rig_dir, state_path, against, backend, test, connections, server, repeat_no, kind,
           tera_render('call.tera', {run_id: run_id, backend: backend, test: test, connections: connections, server: server, repeat_no: repeat_no,
               expected: expected, seconds: seconds, state_path: state_path, results: concat(rig_dir, '/calls'),
               load: CASE kind WHEN 'speed' THEN load_command ELSE 'true' END,
               request: concat(array_to_string(request_words, ' '), ' --rand-regex-url ''', url, target, ''''),
               sample: concat('curl -sS -w ''\n%{http_code}'' ', array_to_string(request_words, ' '), ' ''', url, sample, '''')
           }::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
    FROM calls ORDER BY repeat_no, hash(test, connections), hash(server, repeat_no)
), called AS MATERIALIZED (
    SELECT array_agg({call: r, receipt: quackapi_selfdispatch(executable_sql)}) AS receipts FROM rendered r
), read_back AS MATERIALIZED (                  -- third step: read the saved rows back
    SELECT receipts AS call_receipts,
           array_agg(quackapi_selfdispatch(concat('FROM read_parquet(''', receipts[1].call.rig_dir, '/calls/run_id=', receipts[1].call.run_id,
                                                  '/**/*.parquet'', hive_partitioning := true, hive_types_autocast := false)'))) AS receipts
    FROM called GROUP BY ALL
), results AS (
    SELECT row.backend::VARCHAR AS backend, row.test::VARCHAR AS test, row.connections::INTEGER AS connections, row.server::VARCHAR AS server,
           row.repeat_no::INTEGER AS repeat_no, row.rps::DOUBLE AS rps, row.p50_ms::DOUBLE AS p50_ms, row.p99_ms::DOUBLE AS p99_ms,
           row.cpu_us_per_request::DOUBLE AS cpu_us_per_request, row.cores_used::DOUBLE AS cores_used,
           row.started_at::TIMESTAMPTZ >= coalesce(lag(row.finished_at::TIMESTAMPTZ) OVER (ORDER BY row.started_at::TIMESTAMPTZ), '-infinity') AS ran_alone,
           string_split(row.answer::VARCHAR, chr(10)) AS lines, array_to_string(lines[:-2], chr(10)) AS body,
           lines[-1] = row.expected::VARCHAR AND map_keys(coalesce(row.statuses::MAP(VARCHAR, BIGINT), MAP {row.expected::VARCHAR: 1})) = [row.expected::VARCHAR]
               AND cardinality(coalesce(row.errors::MAP(VARCHAR, BIGINT), MAP {})) = 0 AS all_correct,
           CASE lines[-1] WHEN '422'            -- the wording of a rejection differs; the rejected fields must not
                THEN list_sort(list_transform(from_json(body, '{"detail":[{"loc":["VARCHAR"]}]}').detail, lambda d: array_to_string(d.loc, '.')))::VARCHAR
                ELSE coalesce(try_cast(body AS JSON)::VARCHAR, body) END AS comparable_answer
    FROM read_back CROSS JOIN UNNEST(receipts) AS b(receipt) CROSS JOIN UNNEST(receipt.rows) AS r(row)
), per_server AS (                              -- a call that failed stays, with its error
    SELECT c.call.backend, c.call.test, c.call.connections, c.call.server, c.call.against, bool_and(coalesce(all_correct, false)) AS all_correct, bool_and(ran_alone) AS ran_alone,
           median(rps) AS rps, median(p50_ms) AS p50_ms, median(p99_ms) AS p99_ms, median(cpu_us_per_request) AS cpu_us,
           median(cores_used) AS cores, array_agg(DISTINCT comparable_answer) AS answers, array_agg(DISTINCT coalesce(c.receipt.error, CASE http_status WHEN '000' THEN concat('server did not answer, see ', c.call.state_path, '.log') END)) AS errors
    FROM read_back CROSS JOIN UNNEST(call_receipts) AS u(c)
    LEFT JOIN (SELECT * EXCLUDE (body), lines[-1] AS http_status FROM results) r ON r.backend = c.call.backend AND r.test = c.call.test AND r.connections = c.call.connections
                       AND r.server = c.call.server AND r.repeat_no = c.call.repeat_no
    GROUP BY ALL
)
SELECT s.backend, s.test, s.connections, s.server, round(s.rps) AS requests_per_s, round(s.rps / f.rps, 2) AS times_fastapi,
       round(s.p50_ms, 2) AS p50_ms, round(s.p99_ms, 2) AS p99_ms, round(s.cpu_us) AS cpu_us_per_request, round(s.cores, 2) AS cores_used,
       s.all_correct, s.answers = f.answers AS same_answer, s.ran_alone, list_filter(s.errors, lambda e: e IS NOT NULL) AS errors
FROM per_server s
LEFT JOIN per_server f ON f.backend = s.backend AND f.test = s.test AND f.connections = s.connections AND f.server = s.against
ORDER BY s.backend, s.test, s.connections, s.server;
