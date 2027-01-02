-- quackapi against FastAPI, as a setup of the benchmark runner (https://github.com/asubbarao/bench-runner). Its docs/SETUP.md explains the columns
-- of project, project_servers and project_tests. Machine paths come from the environment (env.example).
.read pages.sql
.read setup_data.sql
.read setup_upstream.sql

CREATE OR REPLACE VIEW project AS
SELECT 'Quackapi against FastAPI' AS title, 'Quackapi' AS subject, 'FastAPI' AS baseline,
       'Benchmark dashboard comparing the Quackapi web server with FastAPI, route by route: which is faster, by how much, how certain that is, latency, errors, where the time goes, and change by build. Tap a test to open its details.' AS about,
       $$[ -z "$PG_DSN" ] || psql "$PG_DSN" -qc 'TRUNCATE writes'                     # the table that the Postgres insert test fills
         mkdir -p "$RESULTS_DIR/public/static"; words() { seq 300000 | tr '\n' ' ' | head -c "$1"; }
         for size in 1000 100000 1000000; do { printf '{"note":"'; words $size; printf '"}'; } > "$RESULTS_DIR/body-$size.json"; done
         words 1000000 > "$RESULTS_DIR/blob.txt"; words 100000 > "$RESULTS_DIR/public/static/page.txt"$$ AS before_run,
       $$[ -z "$PG_DSN" ] || psql "$PG_DSN" -Atc 'SELECT version()'; "$PYTHON_BIN" -c 'import sys, importlib.metadata as m; print("python", sys.version.split()[0]); [print(p, m.version(p)) for p in ("fastapi", "uvicorn", "uvloop", "httptools", "pydantic", "asyncpg", "psycopg", "duckdb", "aiohttp")]'$$ AS versions_command;

-- One row per server. Every server has its own port, so any set of them can be compared.
-- `against` is the server that a row is compared with. `threads` is request handlers per process, the best for each side in the tuning run.
-- kind 'compare' is what runs by default. The new build, 'quackapi candidate', is only there when CANDIDATE_BIN or LOAD_CANDIDATE is set. kind 'tune' is the same servers with other handler counts, to pick the best for each side.
-- kind 'allocator' is the same servers with another memory allocator. `label` says in words which build a server is.
CREATE OR REPLACE VIEW project_servers AS
WITH listed AS (
    SELECT UNNEST([
        {server: 'quackapi', backend: 'duckdb', port: 8100, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 8, route_files: ['generated_duckdb.sql', 'quackapi_data.sql']},
        {server: 'quackapi candidate', backend: 'duckdb', port: 8101, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 8, route_files: ['generated_duckdb.sql', 'quackapi_data.sql']},
        {server: 'fastapi', backend: 'duckdb', port: 8102, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 8, route_files: []},
        {server: 'quackapi', backend: 'postgres', port: 8300, against: 'fastapi async', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['generated_postgres.sql', 'quackapi_data_pushdown.sql']},
        {server: 'quackapi candidate', backend: 'postgres', port: 8301, against: 'fastapi async', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 32, route_files: ['generated_postgres.sql', 'quackapi_data_pushdown.sql']},
        {server: 'fastapi async', backend: 'postgres', port: 8302, against: 'fastapi async', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []},
        {server: 'fastapi sync', backend: 'postgres', port: 8303, against: 'fastapi async', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []}
    ], recursive := true)
    UNION ALL BY NAME FROM data_servers
), compared AS (
    SELECT * REPLACE (CASE WHEN getenv('COMPARE_BUILDS') <> '' AND starts_with(server, 'quackapi') THEN 'quackapi' ELSE against END AS against)      -- check_speed.sh: the new build against the old one
    FROM listed WHERE server <> 'quackapi candidate' OR concat(getenv('CANDIDATE_BIN'), getenv('LOAD_CANDIDATE')) <> ''
), declared AS (
    SELECT *, server AS setup, CASE server WHEN 'fastapi sync' THEN 'extra' ELSE 'compare' END AS kind FROM compared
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
), commands AS (
    SELECT * REPLACE (coalesce(environment, '') AS environment), CASE WHEN starts_with(server, 'quackapi') THEN 'quackapi' ELSE 'fastapi' END AS family, state_path(backend, server) AS server_files,
       CASE backend WHEN 'duckdb writable' THEN concat(server_files, '.duckdb') WHEN 'duckdb big' THEN getenv('BIG_DB')
                    WHEN 'sqlite' THEN getenv('SQLITE_DB') WHEN 'sqlite writable' THEN concat(server_files, '.sqlite') WHEN 'parquet' THEN getenv('PARQUET_DB') ELSE getenv('BENCH_DB') END AS database,
       concat(getenv('MEMORY_CGROUP'), '/bench-', port) AS cgroup,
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
           [concat('-c "CREATE STATIC files ''/static'' FROM ''', getenv('RESULTS_DIR'), '/public/static''"'),
            concat('-c "FROM quackapi_serve(', port, ', worker_threads := ', threads, ', access_log := false, block := true)"')])
       ELSE list_concat(inside, ['env', environment, 'DUCKDB_THREADS=1', concat('DATA=', CASE WHEN ends_with(backend, 'writable') THEN 'writable' WHEN backend = 'duckdb big' THEN 'big' ELSE 'rich' END),
             coalesce('DUCKDB_MEMORY=' || memory, ''), concat('STATIC_DIR=', getenv('RESULTS_DIR'), '/public/static'), concat('BACKEND=', CASE WHEN starts_with(backend, 'sqlite') THEN 'sqlite' WHEN backend = 'mysql' THEN 'mysql' ELSE replace(replace(setup, 'fastapi ', ''), 'fastapi', 'duckdb') END),
             concat('BENCH_DB=', database), 'PG_DSN="$PG_DSN" MYSQL_DSN="$MYSQL_DSN"', concat('THREADS=', threads), concat('POOL=', threads),
             bin, '-m uvicorn fastapi_app:app --host 127.0.0.1 --no-access-log --log-level warning', concat('--port ', port), concat('--workers ', processes)])
       END AS start_words, array_to_string(start_words, ' ') AS start_command,
       CASE WHEN starts_with(server, 'quackapi')
            THEN concat(bin, ' -unsigned -no-agent -batch -init /dev/null -noheader -list -cmd "LOAD ', extension, '" -c "SELECT concat(''quackapi '', extension_version, '', duckdb '', version()) FROM duckdb_extensions() WHERE extension_name = ''quackapi''"')
            ELSE concat(bin, ' -c "import fastapi, duckdb; print(''fastapi'', fastapi.__version__ + '', duckdb'', duckdb.__version__)"') END AS version_command,
       CASE setup WHEN 'quackapi' THEN getenv('QUACKAPI_LABEL') WHEN 'quackapi candidate' THEN getenv('CANDIDATE_LABEL') ELSE '' END AS label
    FROM declared
)
SELECT server, backend, port, against, kind, label, start_command, prepare, bin, version_command, processes, threads, '/json' AS ready_path,
       CASE setup WHEN 'quackapi' THEN 'subject' WHEN 'quackapi candidate' THEN 'candidate' WHEN against THEN 'baseline' ELSE 'other' END AS role,
       concat_ws(', ', CASE setup WHEN 'quackapi' THEN 'Quackapi' WHEN 'quackapi candidate' THEN 'Quackapi, new build' WHEN 'fastapi sync' THEN 'FastAPI, sync' ELSE 'FastAPI' END,
                 nullif(array_to_string(string_split(server, ', ')[2:], ', '), '')) AS title,
       CASE WHEN family = 'quackapi' THEN '/_rig/live' END AS inside_path, family = 'quackapi' AS has_symbols
FROM commands
UNION ALL BY NAME FROM upstream_servers;

-- One row per test. Tests that read no data run on the DuckDB servers only, because the store cannot matter to them; `json` checks that.
CREATE OR REPLACE VIEW project_tests AS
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
        {test: 'point lookup', area: 'finding one row', target: '/world/[1-9][0-9]{0,3}', sample: '/world/9999', connections: [1, 32, 256]},
        -- Fixed rates that both servers can reach. Above what one of them can answer, a 99th percentile measures how long its queue grew, not how fast it is.
        {test: 'point lookup 1000/s', area: 'finding one row', target: '/world/[1-9][0-9]{0,3}', sample: '/world/1', rate: 1000, backends: ['duckdb', 'postgres', 'sqlite', 'mysql']},
        {test: 'point lookup 500/s', area: 'finding one row', target: '/world/[1-9][0-9]{0,3}', sample: '/world/1', rate: 500, backends: ['parquet']},
        {test: 'list 20', area: 'lists and joins', target: '/orders\?after=[1-8][0-9]{4}&n=20', sample: '/orders?after=5'},
        {test: 'list 1000', area: 'lists and joins', target: '/orders\?after=[1-8][0-9]{4}&n=1000', sample: '/orders?after=50000&n=1000'},
        {test: 'list 1000, gzip', area: 'lists and joins', target: '/gzip/orders\?after=[1-8][0-9]{4}&n=1000', sample: '/gzip/orders?after=50000&n=1000', accept: 'gzip'},
        {test: 'static file 100 KB', area: 'large answers', target: '/static/page.txt', sample: '/static/page.txt', backends: ['duckdb']},
        {test: 'event stream', area: 'large answers', target: '/events', sample: '/events', connections: [2], backends: ['duckdb']},
        {test: 'aggregate 100k', area: 'work inside the database', target: '/stats\?min_quantity=[0-9]', sample: '/stats?min_quantity=3'},
        {test: 'aggregate 100k, crowded', area: 'work inside the database', target: '/stats\?min_quantity=[0-9]', sample: '/stats?min_quantity=3', connections: [256], backends: ['duckdb']},
        {test: 'mixed reads', area: 'work inside the database', target: '/(json|world/[1-9][0-9]{0,3}|orders\?after=[1-8][0-9]{4}&n=20)', sample: '/orders?after=7&n=20'},
        {test: 'insert', area: 'difficult values', target: '/writes', sample: '/writes', body: '{"id":1,"note":"bench"}', expected: '201',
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
SELECT * EXCLUDE (key, accept) REPLACE (coalesce(backends, ['duckdb', 'postgres', 'sqlite', 'mysql', 'parquet']) AS backends),
       list_filter(['X-API-Key: ' || key, 'Accept-Encoding: ' || accept], lambda h: h IS NOT NULL) AS headers
FROM declared
UNION ALL BY NAME FROM upstream_tests;
