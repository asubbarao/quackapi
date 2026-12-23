-- What the rig can run, as rows. Load this into the runner's database, then run rig.sql as often as you like.
-- Machine paths come from the environment (env.example).

CREATE OR REPLACE VIEW settings AS
SELECT coalesce(nullif(getenv('RUN_ID'), ''), strftime(get_current_timestamp(), '%Y%m%d-%H%M%S')) AS run_id,
       getenv('RIG_DIR') AS rig_dir,                                   -- pid files, server logs, and the Parquet copies
       getenv('SERVER_CPUS') AS server_cpus, getenv('LOAD_CPUS') AS load_cpus,
       coalesce(nullif(getenv('REPEATS'), ''), '5')::INTEGER AS repeats,
       coalesce(nullif(getenv('SECONDS'), ''), '5')::INTEGER AS seconds,
       getenv('OHA_BIN') AS oha_bin, getenv('PYTHON_BIN') AS python_bin;              -- PG_DSN stays in the environment, so no password is logged

-- One row per server. Every server has its own port, so any set of them can be compared.
-- `against` is the server that a row is compared with. `threads` is request handlers per process.
-- kind 'compare' is the comparison. kind 'tune' is the same servers with other handler counts, to pick the best for each side.
CREATE OR REPLACE VIEW servers AS
WITH compared AS (
    SELECT UNNEST([
        {server: 'quackapi', backend: 'duckdb', port: 8100, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_tables.sql', 'quackapi_data.sql']},
        {server: 'quackapi candidate', backend: 'duckdb', port: 8101, against: 'fastapi', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_tables.sql', 'quackapi_data.sql']},
        {server: 'fastapi', backend: 'duckdb', port: 8102, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []},
        {server: 'quackapi', backend: 'postgres', port: 8300, against: 'fastapi async', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_pushdown.sql', 'quackapi_writes.sql', 'quackapi_data_pushdown.sql']},
        {server: 'quackapi candidate', backend: 'postgres', port: 8301, against: 'fastapi async', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_pushdown.sql', 'quackapi_writes.sql', 'quackapi_data_pushdown.sql']},
        {server: 'fastapi async', backend: 'postgres', port: 8302, against: 'fastapi async', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []},
        {server: 'fastapi sync', backend: 'postgres', port: 8303, against: 'fastapi async', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []}
    ], recursive := true)
    UNION ALL BY NAME FROM data_servers
), declared AS (
    SELECT *, server AS setup, 'compare' AS kind FROM compared
    UNION ALL BY NAME
    SELECT * REPLACE (concat(server, ', ', handlers // processes, ' threads') AS server, handlers // processes AS threads, port + 10 * position AS port),
           server AS setup, 'tune' AS kind
    FROM compared CROSS JOIN UNNEST([2, 4, 8, 16, 32]) WITH ORDINALITY AS h(handlers, position)
)
SELECT *, concat(getenv('RIG_DIR'), '/', replace(replace(concat(backend, '-', server), ',', ''), ' ', '-')) AS state_path,
       CASE backend WHEN 'duckdb writable' THEN concat(state_path, '.duckdb') WHEN 'duckdb big' THEN getenv('BIG_DB') ELSE getenv('BENCH_DB') END AS database,
       concat(getenv('MEMORY_CGROUP'), '/rig-', port) AS cgroup,
       -- Run just before the server starts: a fresh file for a server that writes, a memory limit for one that must not cache its table.
       CASE backend WHEN 'duckdb writable' THEN concat('rm -f ', database, '*; ', getenv('RUNNER_BIN'), ' -batch -no-agent -init /dev/null ', database, ' -f seed_writable.sql > /dev/null')
                    WHEN 'duckdb big' THEN concat('mkdir -p ', cgroup, '; echo 512M > "$(ls ', cgroup, '/memory.max ', cgroup, '/memory.limit_in_bytes 2> /dev/null)"')
                    ELSE 'true' END AS prepare,
       CASE backend WHEN 'duckdb big' THEN [concat('sh -c ''echo $$ > ', cgroup, '/cgroup.procs; exec "$@"'' sh')] ELSE [] END AS inside,
       CASE WHEN starts_with(server, 'quackapi') THEN list_concat(
           inside, [bin, '-unsigned -batch -no-agent -init /dev/null :memory:', '-cmd "LOAD quackapi" -cmd "SET threads = 1"'],
           CASE WHEN memory IS NULL THEN [] ELSE [concat('-cmd "SET memory_limit = ''', memory, '''"')] END,
           CASE WHEN starts_with(backend, 'duckdb') THEN [concat('-cmd "ATTACH ''', database, ''' AS bench', CASE backend WHEN 'duckdb writable' THEN '"' ELSE ' (READ_ONLY)"' END)]
                ELSE [concat('-cmd "LOAD ', getenv('LOAD_POSTGRES'), '"'), concat('-cmd "SET pg_pool_max_connections = ', threads, '"'),
                      '-cmd "SET pg_pool_health_check_query = ''''"', '-cmd "ATTACH ''$PG_DSN'' AS bench (TYPE postgres)"'] END,
           list_transform(route_files, lambda f: concat('-f ', f)),
           [concat('-c "FROM quackapi_serve(', port, ', worker_threads := ', threads, ', access_log := false, block := true)"')])
       ELSE list_concat(inside, ['env DUCKDB_THREADS=1', concat('DATA=', CASE backend WHEN 'duckdb writable' THEN 'writable' WHEN 'duckdb big' THEN 'big' ELSE 'rich' END),
             coalesce('DUCKDB_MEMORY=' || memory, ''), concat('BACKEND=', replace(replace(setup, 'fastapi ', ''), 'fastapi', 'duckdb')),
             concat('BENCH_DB=', database), 'PG_DSN="$PG_DSN"', concat('THREADS=', threads), concat('POOL=', threads),
             bin, '-m uvicorn fastapi_app:app --host 127.0.0.1 --no-access-log --log-level warning', concat('--port ', port), concat('--workers ', processes)])
       END AS start_words,
       CASE WHEN starts_with(server, 'quackapi')
            THEN concat(bin, ' -unsigned -no-agent -batch -init /dev/null -noheader -list -cmd "LOAD quackapi" -c "SELECT concat(''quackapi '', extension_version, '', duckdb '', version()) FROM duckdb_extensions() WHERE extension_name = ''quackapi''"')
            ELSE concat(bin, ' -c "import fastapi, duckdb; print(''fastapi'', fastapi.__version__ + '', duckdb'', duckdb.__version__)"') END AS version_command
FROM declared;

-- One row per test. `target` is a rand_regex pattern, so ids vary between requests; `sample` is the one request whose answer
-- is compared between servers. kind 'speed' is measured under load, kind 'answer' only compares the answer.
-- `rate` fixes the arrivals per second and counts waiting time; NULL means as fast as it goes.
CREATE OR REPLACE VIEW tests AS
WITH declared AS (
    SELECT UNNEST([
        {test: 'plaintext', target: '/plaintext', sample: '/plaintext', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [32]},
        {test: 'json', target: '/json', sample: '/json', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [1, 32, 256]},
        {test: 'api key', target: '/secure', sample: '/secure', body: NULL, key: 'bench-secret', expected: '200', rate: NULL, connections: [32]},
        {test: 'validated post', target: '/items', sample: '/items', body: '{"name":"widget","price":12.5,"quantity":3}', key: NULL, expected: '201', rate: NULL, connections: [32]},
        {test: 'rejected post', target: '/items', sample: '/items', body: '{"name":"","price":-1,"quantity":3}', key: NULL, expected: '422', rate: NULL, connections: [32]},
        {test: 'point lookup', target: '/world/[1-9][0-9]{0,3}', sample: '/world/9999', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [1, 32, 256]},
        {test: 'point lookup 2000/s', target: '/world/[1-9][0-9]{0,3}', sample: '/world/1', body: NULL, key: NULL, expected: '200', rate: 2000, connections: [32]},
        {test: 'list 20', target: '/orders\?after=[1-8][0-9]{4}&n=20', sample: '/orders?after=5', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [32]},
        {test: 'list 1000', target: '/orders\?after=[1-8][0-9]{4}&n=1000', sample: '/orders?after=50000&n=1000', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [32]},
        {test: 'aggregate 100k', target: '/stats\?min_quantity=[0-9]', sample: '/stats?min_quantity=3', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [32]},
        {test: 'mixed reads', target: '/(json|world/[1-9][0-9]{0,3}|orders\?after=[1-8][0-9]{4}&n=20)', sample: '/orders?after=7&n=20', body: NULL, key: NULL, expected: '200', rate: NULL, connections: [32]},
        {test: 'new connections 1000/s', target: '/json', sample: '/json', body: NULL, key: NULL, expected: '200', rate: 1000, connections: [32]},
        {test: 'insert', target: '/writes', sample: '/writes', body: '{"id":1,"note":"bench"}', key: NULL, expected: '201', rate: NULL, connections: [32]},
        {test: 'no key', target: NULL, sample: '/secure', body: NULL, key: NULL, expected: '401', rate: NULL, connections: [1]},
        {test: 'wrong key', target: NULL, sample: '/secure', body: NULL, key: 'wrong', expected: '401', rate: NULL, connections: [1]},
        {test: 'empty name', target: NULL, sample: '/items', body: '{"name":"","price":1,"quantity":3}', key: NULL, expected: '422', rate: NULL, connections: [1]},
        {test: 'missing field', target: NULL, sample: '/items', body: '{"name":"widget","price":1}', key: NULL, expected: '422', rate: NULL, connections: [1]},
        {test: 'wrong type', target: NULL, sample: '/items', body: '{"name":"widget","price":"x","quantity":3}', key: NULL, expected: '422', rate: NULL, connections: [1]},
        {test: 'malformed json', target: NULL, sample: '/items', body: '{oops', key: NULL, expected: '422', rate: NULL, connections: [1]},
        {test: 'missing row', target: NULL, sample: '/world/999999', body: NULL, key: NULL, expected: '404', rate: NULL, connections: [1]},
        {test: 'bad id', target: NULL, sample: '/world/abc', body: NULL, key: NULL, expected: '422', rate: NULL, connections: [1]},
        {test: 'list too long', target: NULL, sample: '/orders?after=1&n=9999', body: NULL, key: NULL, expected: '422', rate: NULL, connections: [1]},
        {test: 'missing parameter', target: NULL, sample: '/orders', body: NULL, key: NULL, expected: '422', rate: NULL, connections: [1]}
    ], recursive := true)
    UNION ALL BY NAME FROM data_tests
), filled AS (
    SELECT * REPLACE (coalesce(expected, '200') AS expected, coalesce(connections, CASE WHEN target IS NULL THEN [1] ELSE [32] END) AS connections,
                      coalesce(method, CASE WHEN body IS NULL THEN 'GET' ELSE 'POST' END) AS method, coalesce(before_load, 'true') AS before_load,
                      coalesce(backends, CASE test WHEN 'insert' THEN ['postgres'] ELSE ['duckdb', 'postgres'] END) AS backends) FROM declared   -- FastAPI's processes cannot share a DuckDB file they write
)
SELECT filled.* EXCLUDE (connections), c.connections, CASE WHEN target IS NULL THEN 'answer' ELSE 'speed' END AS kind,
       starts_with(test, 'new connections') AS reconnect
FROM filled CROSS JOIN UNNEST(connections) AS c(connections);

-- The statement that starts each server from scratch, on the server cores, and logs what was started.
CREATE OR REPLACE VIEW server_starts AS
WITH commands AS (
    SELECT v.* EXCLUDE (route_files), s.*, concat('http://127.0.0.1:', port) AS url, concat('taskset -c ', server_cpus, ' ', array_to_string(start_words, ' ')) AS start_command
    FROM servers v CROSS JOIN settings s
)
SELECT *, tera_render('start.tera', c::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
FROM commands c;

-- Every call the rig can make: tests x servers x repeats, each with its load command and its one sample request.
CREATE OR REPLACE VIEW planned_calls AS
WITH requests AS (
    SELECT s.*, v.server, v.backend, v.state_path, v.against, v.port, t.* EXCLUDE (backends), repeat_no,
           concat('http://127.0.0.1:', port) AS url,
           concat_ws(' ', '-H ''Content-Type: application/json'' -d ''' || body || '''', '-H ''X-API-Key: ' || key || '''') AS headers
    FROM servers v CROSS JOIN settings s
    JOIN tests t ON list_contains(t.backends, v.backend)
    CROSS JOIN UNNEST(range(1, CASE t.kind WHEN 'speed' THEN repeats ELSE 1 END + 1)) AS r(repeat_no)
)
SELECT *, CASE kind WHEN 'answer' THEN 'true' ELSE concat_ws(' ', 'taskset -c', load_cpus, oha_bin,
              '--no-tui --output-format json --disable-compression -w -t 60s --worker-threads', len(string_split(load_cpus, ',')), '-c', connections,
              concat('-m ', method), '--latency-correction -q ' || rate, CASE WHEN reconnect THEN '--disable-keepalive' END) END AS load,
       concat_ws(' ', headers, concat('--rand-regex-url ''', url, target, '''')) AS request,
       CASE WHEN during IS NULL THEN 'true' ELSE concat_ws(' ', 'taskset -c', load_cpus, oha_bin, '--no-tui -t 60s -H ''Content-Type: application/json'' -z', concat(seconds + 1, 's'), '-c', during.connections, '-m', during.method,
                          '-q ' || during.rate, '-d ''' || during.body || '''', concat('--rand-regex-url ''', url, during.target, '''')) END AS during_load,
       concat_ws(' ', 'curl -sS -w ''\n%{http_code}'' -X', method, headers, concat('''', url, sample, '''')) AS sample_command
FROM requests;
