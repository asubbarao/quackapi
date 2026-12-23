-- Where a server's time goes, in one query: start the servers, load each with a profiler attached, save the stacks as
-- Parquet. Profiling slows a server down, so nothing here is written to calls/ or compared with FastAPI.
-- Pick what runs in the WHERE clauses of the first two CTEs. Then read the result with profile_views.sql.
WITH picked_tests AS (
    SELECT * FROM tests
    WHERE kind = 'speed' AND connections = 32 AND rate IS NULL
), picked_servers AS (
    SELECT * FROM servers
    WHERE server = 'quackapi'
), start_commands AS (                          -- first step: a clean start of each server on the same cores
    SELECT p.*, s.*, concat('http://127.0.0.1:', port) AS url, concat(rig_dir, '/profiles') AS results,
           [concat('mkdir -p ', results, ';'),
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
), loads AS (                                   -- second step: one profiled load per test and server, one at a time
    SELECT s.* EXCLUDE (receipts), t.* EXCLUDE (backends), 1 AS repeat_no,
           concat(state_path, '-', replace(test, ' ', '-'), '-', connections) AS call_path,
           concat_ws(' ', concat('-H ''Content-Type: application/json'' -d ''' || body || ''''), '-H ''X-API-Key: ' || key || '''',
                     concat('--rand-regex-url ''', url, target, '''')) AS request,
           concat_ws(' ', 'taskset -c', load_cpus, oha_bin, '--no-tui --output-format json --disable-compression -w -t 60s --worker-threads',
                     len(string_split(load_cpus, ',')), '-c', connections, CASE WHEN body IS NULL THEN '-m GET' ELSE '-m POST' END) AS load_command
    FROM started s CROSS JOIN UNNEST(receipts) AS start(receipt)
    JOIN picked_tests t ON list_contains(t.backends, s.backend)
), rendered AS (
    SELECT *, {run_id: run_id, backend: backend, test: test, connections: connections, server: server, repeat_no: repeat_no,
               load: load_command, request: request, seconds: seconds, sample_hz: 499, perf_bin: getenv('PERF_BIN'),
               syscalls: array_to_string(list_transform(['sendto', 'recvfrom', 'poll', 'epoll_wait', 'futex', 'getrandom', 'setsockopt', 'openat', 'read', 'write', 'mmap', 'munmap', 'madvise'],
                                                        lambda c: concat('syscalls:sys_enter_', c)), ','),
               state_path: state_path, call_path: call_path, results: results}::JSON AS holes,
           tera_render('profile.tera', holes, autoescape := false, template_path := 'templates/*.tera') AS profile_sql,
           tera_render('stacks.tera', holes, autoescape := false, template_path := 'templates/*.tera') AS stacks_sql
    FROM loads
), profiled AS MATERIALIZED (
    SELECT array_agg({load: r, receipt: quackapi_selfdispatch(profile_sql)}) AS receipts FROM rendered r
), saved AS (                                   -- third step: the stacks that each load left behind
    SELECT array_agg({load: p.load, profiled: p.receipt, receipt: quackapi_selfdispatch(p.load.stacks_sql)}) AS receipts
    FROM profiled CROSS JOIN UNNEST(receipts) AS u(p)
)
SELECT s.load.run_id, s.load.backend, s.load.test, s.load.connections, s.load.server,
       s.receipt.rows[1]."Count"::BIGINT AS stacks,
       coalesce(s.profiled.error, s.receipt.error, CASE stacks WHEN 0 THEN 'perf recorded nothing: check PERF_BIN and its permissions' END) AS error
FROM saved CROSS JOIN UNNEST(receipts) AS u(s);
