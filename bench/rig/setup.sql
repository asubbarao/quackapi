-- What the rig can run, as rows. Load this into the runner's database, then run rig.sql as often as you like.
-- Machine paths come from the environment (env.example).

CREATE OR REPLACE VIEW settings AS
SELECT coalesce(nullif(getenv('RUN_ID'), ''), strftime(get_current_timestamp(), '%Y%m%d-%H%M%S')) AS run_id,
       getenv('RIG_DIR') AS rig_dir,                                   -- pid files, server logs, and the Parquet copies
       getenv('SERVER_CPUS') AS server_cpus, getenv('LOAD_CPUS') AS load_cpus,
       coalesce(nullif(getenv('REPEATS'), ''), '5')::INTEGER AS repeats,
       coalesce(nullif(getenv('SECONDS'), ''), '5')::INTEGER AS seconds,
       coalesce(nullif(getenv('WARMUP'), ''), '2s') AS warmup,
       coalesce(nullif(getenv('BATCH'), ''), '1000')::INTEGER AS batch,         -- how many repeats to do before stopping; the next start does the next ones
       getenv('OHA_BIN') AS oha_bin, getenv('PYTHON_BIN') AS python_bin;              -- PG_DSN stays in the environment, so no password is logged

-- One row per server. Every server has its own port, so any set of them can be compared.
-- `against` is the server that a row is compared with. `threads` is request handlers per process, the best for each side in the tuning run.
-- kind 'compare' is the comparison. kind 'tune' is the same servers with other handler counts, to pick the best for each side.
-- kind 'allocator' is the same servers with another memory allocator. `label` says in words which build a server is.
CREATE OR REPLACE VIEW servers AS
WITH compared AS (
    SELECT UNNEST([
        {server: 'quackapi', backend: 'duckdb', port: 8100, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['generated_duckdb.sql', 'quackapi_data.sql']},
        {server: 'quackapi candidate', backend: 'duckdb', port: 8101, against: 'fastapi', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 8, route_files: ['generated_duckdb.sql', 'quackapi_data.sql']},
        {server: 'fastapi', backend: 'duckdb', port: 8102, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 8, route_files: []},
        {server: 'quackapi', backend: 'postgres', port: 8300, against: 'fastapi async', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['generated_postgres.sql', 'quackapi_data_pushdown.sql']},
        {server: 'quackapi candidate', backend: 'postgres', port: 8301, against: 'fastapi async', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, route_files: ['generated_postgres.sql', 'quackapi_data_pushdown.sql']},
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
    UNION ALL BY NAME
    SELECT * REPLACE (concat(server, ', ', a.allocator) AS server, port + a.port_step AS port), server AS setup, 'allocator' AS kind, a.environment
    FROM compared CROSS JOIN UNNEST([
        {allocator: 'larger tcache', port_step: 60, environment: 'GLIBC_TUNABLES=glibc.malloc.tcache_count=65535'},
        {allocator: 'jemalloc', port_step: 70, environment: concat('LD_PRELOAD=', getenv('JEMALLOC'))}
    ]) AS u(a)
)
SELECT * REPLACE (coalesce(environment, '') AS environment), concat(getenv('RIG_DIR'), '/', replace(replace(concat(backend, '-', server), ',', ''), ' ', '-')) AS state_path,
       CASE backend WHEN 'duckdb writable' THEN concat(state_path, '.duckdb') WHEN 'duckdb big' THEN getenv('BIG_DB')
                    WHEN 'sqlite' THEN getenv('SQLITE_DB') WHEN 'sqlite writable' THEN concat(state_path, '.sqlite') WHEN 'parquet' THEN getenv('PARQUET_DB') ELSE getenv('BENCH_DB') END AS database,
       concat(getenv('MEMORY_CGROUP'), '/rig-', port) AS cgroup,
       -- What a quackapi server loads: the extension file of its build, or 'quackapi' when `bin` has it built in.
       coalesce(nullif(CASE setup WHEN 'quackapi candidate' THEN getenv('LOAD_CANDIDATE') ELSE getenv('LOAD_QUACKAPI') END, ''), 'quackapi') AS extension,
       -- Run just before the server starts: a fresh file for a server that writes, a memory limit for one that must not cache its table.
       CASE backend WHEN 'duckdb writable' THEN concat('rm -f ', database, '*; ', getenv('RUNNER_BIN'), ' -batch -no-agent -init /dev/null ', database, ' -f seed_writable.sql > /dev/null')
                    WHEN 'sqlite writable' THEN concat('rm -f ', database, '*; ', getenv('RUNNER_BIN'), ' -unsigned -batch -no-agent -init /dev/null -cmd "LOAD ', getenv('LOAD_SQLITE'), '" -cmd "ATTACH ''', database, ''' AS lite (TYPE sqlite, JOURNAL_MODE ''WAL'')" -f seed_sqlite_writable.sql > /dev/null')
                    WHEN 'duckdb big' THEN concat('mkdir -p ', cgroup, '; echo 512M > "$(ls ', cgroup, '/memory.max ', cgroup, '/memory.limit_in_bytes 2> /dev/null)"')
                    ELSE 'true' END AS prepare,
       CASE backend WHEN 'duckdb big' THEN [concat('sh -c ''echo $$ > ', cgroup, '/cgroup.procs; exec "$@"'' sh')] ELSE [] END AS inside,
       CASE WHEN starts_with(server, 'quackapi') THEN list_concat(
           inside, ['env', environment, bin, '-unsigned -batch -no-agent -init /dev/null :memory:', concat('-cmd "LOAD ', extension, '" -cmd "SET threads = 1"')],
           CASE WHEN memory IS NULL THEN [] ELSE [concat('-cmd "SET memory_limit = ''', memory, '''"')] END,
           CASE WHEN starts_with(backend, 'sqlite') THEN [concat('-cmd "LOAD ', getenv('LOAD_SQLITE'), '"'), concat('-cmd "ATTACH ''', database, ''' AS bench (TYPE sqlite', CASE backend WHEN 'sqlite' THEN ', READ_ONLY' ELSE '' END, ')"')]
                -- asyncmy does not encrypt on its own, and the extension does.
                WHEN backend = 'mysql' THEN [concat('-cmd "LOAD ', getenv('LOAD_MYSQL'), '"'), concat('-cmd "SET mysql_pool_size = ', threads, '"'), '-cmd "ATTACH ''$MYSQL_DSN ssl_mode=disabled compress=false'' AS bench (TYPE mysql)"']
                WHEN starts_with(backend, 'duckdb') OR backend = 'parquet' THEN [concat('-cmd "ATTACH ''', database, ''' AS bench', CASE backend WHEN 'duckdb writable' THEN '"' ELSE ' (READ_ONLY)"' END)]
                ELSE [concat('-cmd "LOAD ', getenv('LOAD_POSTGRES'), '"'), concat('-cmd "SET pg_pool_max_connections = ', threads, '"'),
                      '-cmd "SET pg_pool_health_check_query = ''''"', '-cmd "ATTACH ''$PG_DSN'' AS bench (TYPE postgres)"'] END,
           list_transform(list_concat(route_files, CASE getenv('LIVE') WHEN 'inside' THEN ['quackapi_live.sql'] ELSE [] END), lambda f: concat('-f ', f)),
           [concat('-c "CREATE STATIC files ''/static'' FROM ''', getenv('RIG_DIR'), '/public/static''"'),
            concat('-c "FROM quackapi_serve(', port, ', worker_threads := ', threads, ', access_log := false, block := true)"')])
       ELSE list_concat(inside, ['env', environment, 'DUCKDB_THREADS=1', concat('DATA=', CASE WHEN ends_with(backend, 'writable') THEN 'writable' WHEN backend = 'duckdb big' THEN 'big' ELSE 'rich' END),
             coalesce('DUCKDB_MEMORY=' || memory, ''), concat('STATIC_DIR=', getenv('RIG_DIR'), '/public/static'), concat('BACKEND=', CASE WHEN starts_with(backend, 'sqlite') THEN 'sqlite' WHEN backend = 'mysql' THEN 'mysql' ELSE replace(replace(setup, 'fastapi ', ''), 'fastapi', 'duckdb') END),
             concat('BENCH_DB=', database), 'PG_DSN="$PG_DSN" MYSQL_DSN="$MYSQL_DSN"', concat('THREADS=', threads), concat('POOL=', threads),
             bin, '-m uvicorn fastapi_app:app --host 127.0.0.1 --no-access-log --log-level warning', concat('--port ', port), concat('--workers ', processes)])
       END AS start_words,
       CASE WHEN starts_with(server, 'quackapi')
            THEN concat(bin, ' -unsigned -no-agent -batch -init /dev/null -noheader -list -cmd "LOAD ', extension, '" -c "SELECT concat(''quackapi '', extension_version, '', duckdb '', version()) FROM duckdb_extensions() WHERE extension_name = ''quackapi''"')
            ELSE concat(bin, ' -c "import fastapi, duckdb; print(''fastapi'', fastapi.__version__ + '', duckdb'', duckdb.__version__)"') END AS version_command,
       CASE setup WHEN 'quackapi' THEN getenv('QUACKAPI_LABEL') WHEN 'quackapi candidate' THEN getenv('CANDIDATE_LABEL') ELSE '' END AS label
FROM declared;

-- One row per test. `target` is a rand_regex pattern, so ids vary between requests; `sample` is the one request whose answer
-- is compared between servers. kind 'speed' is measured under load, 'long' is one long load that watches memory, 'stress'
-- can leave a server stuck for a while, so it runs apart from the others and at most 10 times, and
-- 'answer' only compares the answer.
-- `area` groups tests. Tests that read no data run on the DuckDB servers only, because the store cannot matter to them; `json` checks that. `rate` fixes the arrivals per second and counts waiting time; NULL means as fast as it goes.
-- `body_file` is a file that run.tera writes, sent as the body or, when `form` is set, as a form upload.
-- `beside` is what other clients do during the load: 'idle' clients connect and stay silent, 'slow' ones never finish a request.
-- `before_load` is a shell command run before the warmup; `$url` is the server's address. `during` is a second load, {method, target, body, connections, rate}, beside the measured one.
CREATE OR REPLACE VIEW tests AS
WITH declared AS (
    SELECT UNNEST([
        {test: 'plaintext', area: 'small answers', target: '/plaintext', sample: '/plaintext', method: NULL, before_load: NULL, backends: ['duckdb']},
        {test: 'json', area: 'small answers', target: '/json', sample: '/json', connections: [1, 32, 256, 1000], backends: ['duckdb', 'postgres']},
        {test: 'api key', area: 'small answers', target: '/secure', sample: '/secure', key: 'bench-secret', backends: ['duckdb']},
        {test: 'unknown path', area: 'errors', target: '/nope', sample: '/nope', expected: '404', backends: ['duckdb']},
        {test: 'validated post', area: 'bodies', target: '/items', sample: '/items', body: '{"name":"widget","price":12.5,"quantity":3}', expected: '201', backends: ['duckdb']},
        {test: 'rejected post', area: 'errors', target: '/items', sample: '/items', body: '{"name":"","price":-1,"quantity":3}', expected: '422', backends: ['duckdb']},
        {test: 'body 1 KB', area: 'bodies', target: '/notes', sample: '/notes', body_file: 'body-1000.json', expected: '201', backends: ['duckdb']},
        {test: 'body 100 KB', area: 'bodies', target: '/notes', sample: '/notes', body_file: 'body-100000.json', expected: '201', backends: ['duckdb']},
        {test: 'body 1 MB', area: 'bodies', target: '/notes', sample: '/notes', body_file: 'body-1000000.json', expected: '201', backends: ['duckdb']},
        {test: 'upload 1 MB', area: 'bodies', target: '/upload', sample: '/upload', body_file: 'blob.txt', form: true, expected: '201', backends: ['duckdb']},
        {test: 'point lookup', area: 'data', target: '/world/[1-9][0-9]{0,3}', sample: '/world/9999', connections: [1, 32, 256]},
        {test: 'point lookup 2000/s', area: 'data', target: '/world/[1-9][0-9]{0,3}', sample: '/world/1', rate: 2000},
        {test: 'list 20', area: 'data', target: '/orders\?after=[1-8][0-9]{4}&n=20', sample: '/orders?after=5'},
        {test: 'list 1000', area: 'data', target: '/orders\?after=[1-8][0-9]{4}&n=1000', sample: '/orders?after=50000&n=1000'},
        {test: 'list 1000, gzip', area: 'large answers', target: '/gzip/orders\?after=[1-8][0-9]{4}&n=1000', sample: '/gzip/orders?after=50000&n=1000', accept: 'gzip'},
        {test: 'static file 100 KB', area: 'large answers', target: '/static/page.txt', sample: '/static/page.txt', backends: ['duckdb']},
        {test: 'event stream', area: 'large answers', target: '/events', sample: '/events', connections: [2], backends: ['duckdb']},
        {test: 'aggregate 100k', area: 'data', target: '/stats\?min_quantity=[0-9]', sample: '/stats?min_quantity=3'},
        {test: 'aggregate 100k, crowded', area: 'data', target: '/stats\?min_quantity=[0-9]', sample: '/stats?min_quantity=3', connections: [256], backends: ['duckdb']},
        {test: 'mixed reads', area: 'data', target: '/(json|world/[1-9][0-9]{0,3}|orders\?after=[1-8][0-9]{4}&n=20)', sample: '/orders?after=7&n=20'},
        {test: 'insert', area: 'data', target: '/writes', sample: '/writes', body: '{"id":1,"note":"bench"}', expected: '201',
         backends: ['postgres']},                       -- FastAPI's processes cannot share a DuckDB file they write
        {test: 'new connections 1000/s', area: 'clients', target: '/json', sample: '/json', rate: 1000, reconnect: true, backends: ['duckdb']},
        {test: 'json beside 100 idle clients', area: 'clients', target: '/json', sample: '/json', rate: 1000, beside: 'idle', beside_clients: 100, backends: ['duckdb']},
        {test: 'json beside 100 slow clients', area: 'clients', kind: 'stress', target: '/json', sample: '/json', rate: 1000, beside: 'slow', beside_clients: 100, backends: ['duckdb']},
        {test: 'mixed reads, 2 minutes', area: 'long runs', kind: 'long', target: '/(json|world/[1-9][0-9]{0,3}|orders\?after=[1-8][0-9]{4}&n=20)', sample: '/orders?after=7&n=20', load_seconds: 120},
        {test: 'no key', area: 'errors', kind: 'answer', sample: '/secure', expected: '401'},
        {test: 'wrong key', area: 'errors', kind: 'answer', sample: '/secure', key: 'wrong', expected: '401'},
        {test: 'empty name', area: 'errors', kind: 'answer', sample: '/items', body: '{"name":"","price":1,"quantity":3}', expected: '422'},
        {test: 'missing field', area: 'errors', kind: 'answer', sample: '/items', body: '{"name":"widget","price":1}', expected: '422'},
        {test: 'wrong type', area: 'errors', kind: 'answer', sample: '/items', body: '{"name":"widget","price":"x","quantity":3}', expected: '422'},
        {test: 'malformed json', area: 'errors', kind: 'answer', sample: '/items', body: '{oops', expected: '422'},
        {test: 'missing row', area: 'errors', kind: 'answer', sample: '/world/999999', expected: '404'},
        {test: 'bad id', area: 'errors', kind: 'answer', sample: '/world/abc', expected: '422'},
        {test: 'list too long', area: 'errors', kind: 'answer', sample: '/orders?after=1&n=9999', expected: '422'},
        {test: 'missing parameter', area: 'errors', kind: 'answer', sample: '/orders', expected: '422'},
        {test: 'wrong method', area: 'errors', kind: 'answer', sample: '/items', expected: '405'}
    ], recursive := true)
    UNION ALL BY NAME FROM data_tests
)
SELECT test, area, kind, target, sample, body, body_file, coalesce(form, false) AS form, key, accept, expected, rate, UNNEST(connections) AS connections,
       coalesce(method, CASE WHEN body IS NULL AND body_file IS NULL THEN 'GET' ELSE 'POST' END) AS method,
       coalesce(reconnect, false) AS reconnect, coalesce(before_load, 'true') AS before_load, beside, coalesce(beside_clients, 0) AS beside_clients, during, load_seconds, backends
FROM (SELECT * REPLACE (coalesce(kind, 'speed') AS kind, coalesce(expected, '200') AS expected, coalesce(backends, ['duckdb', 'postgres', 'sqlite', 'mysql', 'parquet']) AS backends,
                        coalesce(connections, CASE kind WHEN 'answer' THEN [1] ELSE [32] END) AS connections) FROM declared);

-- The statement that starts each server from scratch, on the server cores, and logs what was started.
CREATE OR REPLACE VIEW server_starts AS
WITH commands AS (
    SELECT v.* EXCLUDE (route_files), s.*, concat('http://127.0.0.1:', port) AS url, concat('taskset -c ', server_cpus, ' ', array_to_string(start_words, ' ')) AS start_command
    FROM servers v CROSS JOIN settings s
)
SELECT *, tera_render('start.tera', c::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
FROM commands c;

-- Every call the rig can make: tests x servers x repeats, each with its load command, its one sample request, and what other clients do meanwhile.
CREATE OR REPLACE VIEW planned_calls AS
WITH requests AS (
    SELECT s.* REPLACE (coalesce(load_seconds, seconds) AS seconds), v.server, v.backend, v.state_path, v.against, v.port, t.* EXCLUDE (backends, load_seconds), repeat_no,
           concat('http://127.0.0.1:', port) AS url, body IS NOT NULL OR body_file IS NOT NULL AS sends_body,
           concat_ws(' ', '-H ''X-API-Key: ' || key || '''', '-H ''Accept-Encoding: ' || accept || '''',
                     CASE WHEN sends_body AND NOT form THEN '-H ''Content-Type: application/json''' END, '-d ''' || body || '''',
                     CASE WHEN form THEN '-F ''file=@' || rig_dir || '/' || body_file || '''' END) AS headers,
           rig_dir || '/' || CASE WHEN NOT form THEN body_file END AS raw_body
    FROM servers v CROSS JOIN settings s
    JOIN tests t ON list_contains(t.backends, v.backend)
    CROSS JOIN UNNEST(range(1, CASE t.kind WHEN 'speed' THEN repeats WHEN 'stress' THEN least(repeats, 10) ELSE 1 END + 1)) AS r(repeat_no)
)
SELECT *, CASE kind WHEN 'answer' THEN 'true' ELSE concat_ws(' ', 'taskset -c', load_cpus, oha_bin,
              '--no-tui --output-format json --disable-compression -w -t', CASE kind WHEN 'stress' THEN '5s' ELSE '60s' END, '--worker-threads', len(string_split(load_cpus, ',')), '-c', connections,
              '-m', method, '--latency-correction -q ' || rate, CASE WHEN reconnect THEN '--disable-keepalive' END) END AS load,
       concat_ws(' ', headers, '-D ' || raw_body, concat('--rand-regex-url ''', url, target, '''')) AS request,
       concat_ws(' ', 'curl -sS -w ''\n%{http_code}'' -X', method, CASE WHEN accept IS NOT NULL THEN '--compressed' END, headers, '--data-binary @' || raw_body, concat('''', url, sample, '''')) AS sample_command,
       CASE WHEN during IS NOT NULL THEN concat_ws(' ', 'exec taskset -c', load_cpus, oha_bin, '--no-tui -z 600s -H ''Content-Type: application/json'' -c', during.connections, '-m', during.method,
                      '-q ' || during.rate, '-d ''' || during.body || '''', concat('--rand-regex-url ''', url, during.target, ''''))
            WHEN beside IS NULL THEN 'true' ELSE concat('timeout 600 bash -c ''for i in $(seq ', beside_clients, '); do exec {f}<>/dev/tcp/127.0.0.1/', port, '; clients="$clients $f"; done; ',
            CASE beside WHEN 'slow' THEN 'for f in $clients; do printf "GET /json HTTP/1.1\r\nHost: slow\r\n" >&$f; done; ' END,
            'while sleep 1; do ', CASE beside WHEN 'slow' THEN 'for f in $clients; do printf "X-Slow: 1\r\n" >&$f; done' ELSE ':' END, '; done''') END AS beside_command
FROM requests;
