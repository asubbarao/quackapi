-- What the rig can run, as rows. Load this once into the runner's database, then run rig.sql as often as you like.
-- Machine paths come from the environment (env.example).

CREATE OR REPLACE VIEW settings AS
SELECT coalesce(nullif(getenv('RUN_ID'), ''), strftime(get_current_timestamp(), '%Y%m%d-%H%M%S')) AS run_id,
       getenv('RIG_DIR') AS rig_dir,                                   -- pid files, logs, and the Parquet results
       getenv('SERVER_CPUS') AS server_cpus, getenv('LOAD_CPUS') AS load_cpus,
       coalesce(nullif(getenv('REPEATS'), ''), '3')::INTEGER AS repeats,
       coalesce(nullif(getenv('SECONDS'), ''), '5')::INTEGER AS seconds,
       getenv('OHA_BIN') AS oha_bin;

-- One row per server. Every server has its own port, so any set of them can be compared.
-- `against` is the server that a row is compared with. `threads` x `processes` is 32 request handlers on every row.
CREATE OR REPLACE VIEW servers AS
WITH declared AS (
    SELECT UNNEST([
        {server: 'quackapi', backend: 'duckdb', port: 8100, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_tables.sql']},
        {server: 'quackapi candidate', backend: 'duckdb', port: 8101, against: 'fastapi', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_tables.sql']},
        {server: 'fastapi', backend: 'duckdb', port: 8102, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []},
        {server: 'quackapi', backend: 'postgres', port: 8200, against: 'fastapi async', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_pushdown.sql', 'quackapi_writes.sql']},
        {server: 'quackapi candidate', backend: 'postgres', port: 8201, against: 'fastapi async', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, route_files: ['quackapi_routes.sql', 'quackapi_pushdown.sql', 'quackapi_writes.sql']},
        {server: 'fastapi async', backend: 'postgres', port: 8202, against: 'fastapi async', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []},
        {server: 'fastapi sync', backend: 'postgres', port: 8203, against: 'fastapi async', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, route_files: []}
    ], recursive := true)
)
SELECT *, concat(getenv('RIG_DIR'), '/', backend, '-', replace(server, ' ', '-')) AS state_path,
       CASE WHEN starts_with(server, 'quackapi') THEN list_concat(
           [bin, '-unsigned -batch -no-agent -init /dev/null :memory:', '-cmd "LOAD quackapi" -cmd "SET threads = 1"'],
           CASE backend WHEN 'duckdb' THEN [concat('-cmd "ATTACH ''', getenv('BENCH_DB'), ''' AS bench (READ_ONLY)"')]
                ELSE [concat('-cmd "LOAD ', getenv('LOAD_POSTGRES'), '"'), concat('-cmd "SET pg_pool_max_connections = ', threads, '"'),
                      '-cmd "SET pg_pool_health_check_query = ''''"', concat('-cmd "ATTACH ''', getenv('PG_DSN'), ''' AS bench (TYPE postgres)"')] END,
           list_transform(route_files, lambda f: concat('-f ', f)),
           [concat('-c "FROM quackapi_serve(', port, ', worker_threads := ', threads, ', access_log := false, block := true)"')])
       ELSE ['env DUCKDB_THREADS=1', concat('BACKEND=', replace(replace(server, 'fastapi ', ''), 'fastapi', 'duckdb')),
             concat('BENCH_DB=', getenv('BENCH_DB')), concat('PG_DSN=', getenv('PG_DSN')), concat('THREADS=', threads), concat('POOL=', threads),
             bin, '-m uvicorn fastapi_app:app --host 127.0.0.1 --no-access-log --log-level warning', concat('--port ', port), concat('--workers ', processes)]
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
)
SELECT declared.* EXCLUDE (connections), c.connections, CASE WHEN target IS NULL THEN 'answer' ELSE 'speed' END AS kind,
       CASE test WHEN 'insert' THEN ['postgres'] ELSE ['duckdb', 'postgres'] END AS backends   -- FastAPI's processes cannot share a DuckDB file they write
FROM declared CROSS JOIN UNNEST(connections) AS c(connections);
