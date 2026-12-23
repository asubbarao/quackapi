-- What the benchmark runs, as rows. Edit this file to change the comparison; run.sql only executes it.
-- Machine-specific values come from the environment (see README.md).

CREATE OR REPLACE VIEW bench_env AS
SELECT getenv('DUCKDB_BIN') AS duckdb_bin,
       getenv('DUCKDB_DRAFT_BIN') AS duckdb_draft_bin,  -- a build of an unmerged quackapi change, for the draft stacks
       getenv('LOAD_POSTGRES') AS load_postgres,   -- LOAD target: an extension name or a quoted path
       getenv('PYTHON_BIN') AS python_bin,
       getenv('OHA_BIN') AS oha_bin,
       getenv('BENCH_DB') AS bench_db,
       getenv('PG_DSN') AS pg_dsn,
       getenv('RUN_DIR') AS run_dir,
       getenv('SERVER_CPUS') AS server_cpus,       -- comma-separated core lists
       getenv('LOAD_CPUS') AS load_cpus,
       getenv('JEMALLOC') AS jemalloc,             -- path to libjemalloc.so.2, for the allocator variant
       getenv('RUN_ID') AS run_id,
       getenv('QUACKAPI_COMMIT') AS quackapi_commit,
       getenv('DRAFT_COMMIT') AS draft_commit,
       getenv('MATRIX') AS matrix,
       getenv('REPEATS')::INTEGER AS repeats,
       getenv('SECONDS_PER_CELL')::INTEGER AS seconds_per_cell;

-- One row per server setup. `matrix` says which run it belongs to: `tune` picks each side's best setup, `main` compares,
-- `defaults` leaves both sides at their own defaults, for running with every core shared.
CREATE OR REPLACE VIEW stacks AS
SELECT UNNEST([
    {track: 'duckdb', stack: 'quackapi', framework: 'quackapi', backend: 'duckdb', port: 8000, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql'], matrix: ['tune', 'main']},
    {track: 'duckdb', stack: 'quackapi-draft', framework: 'quackapi', backend: 'duckdb', port: 8000, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'draft', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql'], matrix: ['tune', 'main']},
    {track: 'duckdb', stack: 'quackapi-duckdb2', framework: 'quackapi', backend: 'duckdb', port: 8000, workers: 1, threads: 32, duckdb_threads: 2, serve_options: '', build: 'main', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql'], matrix: ['tune']},
    {track: 'duckdb', stack: 'quackapi-http8', framework: 'quackapi', backend: 'duckdb', port: 8000, workers: 1, threads: 8, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql'], matrix: ['tune']},
    {track: 'duckdb', stack: 'quackapi-jemalloc', framework: 'quackapi', backend: 'duckdb', port: 8000, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'main', preload: 'jemalloc', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql'], matrix: ['tune']},
    {track: 'duckdb', stack: 'fastapi', framework: 'fastapi', backend: 'duckdb', port: 8001, workers: 2, threads: 16, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['tune', 'main']},
    {track: 'duckdb', stack: 'fastapi-w1', framework: 'fastapi', backend: 'duckdb', port: 8001, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['tune']},
    {track: 'duckdb', stack: 'fastapi-w4', framework: 'fastapi', backend: 'duckdb', port: 8001, workers: 4, threads: 8, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['tune']},
    {track: 'duckdb', stack: 'quackapi-defaults', framework: 'quackapi', backend: 'duckdb', port: 8000, workers: 1, threads: 32, duckdb_threads: 4, serve_options: '', build: 'main', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql'], matrix: ['defaults']},
    {track: 'duckdb', stack: 'fastapi-defaults-w1', framework: 'fastapi', backend: 'duckdb', port: 8001, workers: 1, threads: 40, duckdb_threads: 4, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['defaults']},
    {track: 'duckdb', stack: 'fastapi-defaults-w4', framework: 'fastapi', backend: 'duckdb', port: 8001, workers: 4, threads: 40, duckdb_threads: 4, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['defaults']},
    {track: 'postgres', stack: 'quackapi', framework: 'quackapi', backend: 'postgres', port: 8000, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_pushdown.sql', 'quackapi_writes.sql'], matrix: ['tune', 'main']},
    {track: 'postgres', stack: 'quackapi-draft', framework: 'quackapi', backend: 'postgres', port: 8000, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'draft', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_pushdown.sql', 'quackapi_writes.sql'], matrix: ['tune', 'main']},
    {track: 'postgres', stack: 'quackapi-attach', framework: 'quackapi', backend: 'postgres', port: 8000, workers: 1, threads: 32, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: ['quackapi_routes.sql', 'quackapi_tables.sql', 'quackapi_writes.sql'], matrix: ['tune']},
    {track: 'postgres', stack: 'fastapi-sync', framework: 'fastapi', backend: 'sync', port: 8001, workers: 2, threads: 16, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['tune', 'main']},
    {track: 'postgres', stack: 'fastapi-async', framework: 'fastapi', backend: 'async', port: 8001, workers: 2, threads: 16, duckdb_threads: 1, serve_options: '', build: 'main', preload: '', route_files: [], matrix: ['tune', 'main']}
], recursive := true);

-- One row per kind of request. `target` is a rand_regex pattern, so ids vary from request to request.
-- `rate` fixes the arrival rate (requests per second) and counts waiting time in the latency; NULL means as fast as it goes.
CREATE OR REPLACE VIEW workloads AS
SELECT UNNEST([
    {workload: 'plaintext', target: '/plaintext', body: NULL, expected: '200', rate: NULL, connections: [32], matrix: ['main']},
    {workload: 'json', target: '/json', body: NULL, expected: '200', rate: NULL, connections: [1, 32, 256], matrix: ['tune', 'main', 'defaults']},
    {workload: 'secure', target: '/secure', body: NULL, expected: '200', rate: NULL, connections: [32], matrix: ['main']},
    {workload: 'validated post', target: '/items', body: '{"name":"widget","price":12.5,"quantity":3}', expected: '201', rate: NULL, connections: [32], matrix: ['main']},
    {workload: 'rejected post', target: '/items', body: '{"name":"","price":-1,"quantity":3}', expected: '422', rate: NULL, connections: [32], matrix: ['main']},
    {workload: 'point lookup', target: '/world/[1-9][0-9]{0,3}', body: NULL, expected: '200', rate: NULL, connections: [1, 32, 256], matrix: ['tune', 'main', 'defaults']},
    {workload: 'point lookup, 2000/s', target: '/world/[1-9][0-9]{0,3}', body: NULL, expected: '200', rate: 2000, connections: [32], matrix: ['main']},
    {workload: 'list 20', target: '/orders\?after=[1-8][0-9]{4}&n=20', body: NULL, expected: '200', rate: NULL, connections: [32], matrix: ['tune', 'main', 'defaults']},
    {workload: 'list 1000', target: '/orders\?after=[1-8][0-9]{4}&n=1000', body: NULL, expected: '200', rate: NULL, connections: [32], matrix: ['tune', 'main', 'defaults']},
    {workload: 'aggregate 100k', target: '/stats\?min_quantity=[0-9]', body: NULL, expected: '200', rate: NULL, connections: [32], matrix: ['tune', 'main', 'defaults']},
    {workload: 'insert', target: '/writes', body: '{"id":1,"note":"bench"}', expected: '201', rate: NULL, connections: [32], matrix: ['main']}
], recursive := true);

-- Requests whose answers must match on every stack before any speed number counts.
CREATE OR REPLACE VIEW contract_cases AS
SELECT UNNEST([
    {case_name: 'plaintext', target: '/plaintext', body: NULL, key: NULL},
    {case_name: 'json', target: '/json', body: NULL, key: NULL},
    {case_name: 'secure with key', target: '/secure', body: NULL, key: 'bench-secret'},
    {case_name: 'secure without key', target: '/secure', body: NULL, key: NULL},
    {case_name: 'secure wrong key', target: '/secure', body: NULL, key: 'wrong'},
    {case_name: 'valid item', target: '/items', body: '{"name":"widget","price":12.5,"quantity":3}', key: NULL},
    {case_name: 'item empty name', target: '/items', body: '{"name":"","price":1,"quantity":3}', key: NULL},
    {case_name: 'item missing field', target: '/items', body: '{"name":"widget","price":1}', key: NULL},
    {case_name: 'item bad type', target: '/items', body: '{"name":"widget","price":"x","quantity":3}', key: NULL},
    {case_name: 'item two errors', target: '/items', body: '{"name":"","price":-1,"quantity":3}', key: NULL},
    {case_name: 'item malformed json', target: '/items', body: '{oops', key: NULL},
    {case_name: 'world 1', target: '/world/1', body: NULL, key: NULL},
    {case_name: 'world 9999', target: '/world/9999', body: NULL, key: NULL},
    {case_name: 'world missing', target: '/world/999999', body: NULL, key: NULL},
    {case_name: 'world bad id', target: '/world/abc', body: NULL, key: NULL},
    {case_name: 'orders default n', target: '/orders?after=5', body: NULL, key: NULL},
    {case_name: 'orders 1000', target: '/orders?after=50000&n=1000', body: NULL, key: NULL},
    {case_name: 'orders n too large', target: '/orders?after=1&n=9999', body: NULL, key: NULL},
    {case_name: 'orders missing after', target: '/orders', body: NULL, key: NULL},
    {case_name: 'stats', target: '/stats?min_quantity=5', body: NULL, key: NULL},
    {case_name: 'unknown route', target: '/nope', body: NULL, key: NULL}
], recursive := true);
