-- Reads what profile.sql saved. Every number is CPU time in microseconds per request, so servers and tests compare.

-- What each part of a request looks like in a stack. A sample belongs to the matching frame nearest the end of its stack,
-- so time in malloc under the binder counts as binding. Where two rules match one function, the later rule wins.
CREATE OR REPLACE VIEW layers AS
SELECT UNNEST([
    {layer: 'http', frame: '(Httplib|httplib)'},
    {layer: 'quackapi', frame: '(QuackapiHttpServer::|duckdb::Quackapi)'},
    {layer: 'json', frame: '(RowWriter|yyjson|JsonWrit)'},
    {layer: 'start and end query', frame: 'duckdb::(ClientContext::|TransactionContext::|QueryResult::|PreparedStatement::)'},
    {layer: 'open and close connection', frame: 'duckdb::(Connection::~?Connection|ClientContext::~?ClientContext|ClientContext::Destroy|ClientData::)'},
    {layer: 'parse', frame: 'duckdb::(Parser::|ParseIterator::|StatementIterator::|ClientContext::ParseStatements)'},
    {layer: 'bind', frame: 'duckdb::(Binder::|Planner::)'},
    {layer: 'optimize', frame: 'duckdb::(Optimizer::|Planner::Optimize)'},
    {layer: 'physical plan', frame: 'duckdb::PhysicalPlanGenerator::'},
    {layer: 'execute', frame: 'duckdb::(Executor::|ExecutorTask::|PipelineTask::|PipelineExecutor::)'},
    {layer: 'postgres client', frame: '(^PQ|^pq|duckdb::(anon::)?Postgres|QuackapiPostgres)'}
], recursive := true);

-- What the last frame of a stack was doing, whatever layer it is in.
CREATE OR REPLACE VIEW leaf_kinds AS
SELECT UNNEST([
    {kind: 'memory', frame: '^(malloc|calloc|realloc|cfree|free|_int_|operator new|operator delete|unlink_chunk|sysmalloc|tcache|je_)'},
    {kind: 'copy', frame: '^(__mem|mem)(cpy|move|set|cmp)'},
    {kind: 'lock', frame: 'pthread_mutex|futex'}
], recursive := true);

CREATE OR REPLACE VIEW profiled_loads AS
FROM read_parquet(concat(getenv('RIG_DIR'), '/profiles/loads/**/*.parquet'), hive_partitioning := true, hive_types_autocast := false);

-- One row per different stack, with each frame cut down to its function name. The samples give each stack its share of the
-- CPU time that perf counted, so a sample that perf lost does not make a request look cheaper.
CREATE OR REPLACE VIEW profiled_stacks AS
WITH stacks AS (
    SELECT * EXCLUDE (frames), hash(run_id, backend, test, connections, server, repeat_no, frames) AS stack_id,
           list_transform(frames, lambda f: regexp_replace(replace(f, '(anonymous namespace)', 'anon'), '[(\[].*$', '')) AS frames
    FROM read_parquet(concat(getenv('RIG_DIR'), '/profiles/stacks/**/*.parquet'), hive_partitioning := true, hive_types_autocast := false)
)
SELECT s.*, 1000 * l.per_request['task-clock'] * samples / sum(samples) OVER (PARTITION BY run_id, backend, test, connections, server, repeat_no) AS us_per_request
FROM stacks s JOIN profiled_loads l USING (run_id, backend, test, connections, server, repeat_no);

-- The layer of every function name that has one. The later rule wins where two match.
CREATE OR REPLACE VIEW frame_layers AS
SELECT f.frame, arg_max(l.layer, l.rule) AS layer
FROM (SELECT DISTINCT UNNEST(frames) AS frame FROM profiled_stacks) f
JOIN (SELECT *, row_number() OVER () AS rule FROM layers) l ON regexp_matches(f.frame, l.frame)
GROUP BY ALL;

-- Where each request's CPU time goes, by layer. `memory_us` is the part of it spent allocating and freeing.
CREATE OR REPLACE VIEW layer_time AS
WITH frames AS (
    SELECT * EXCLUDE (frames), frames[-1] AS leaf, UNNEST(frames) AS frame, generate_subscripts(frames, 1) AS depth
    FROM profiled_stacks
), placed AS (
    SELECT run_id, backend, test, connections, server, stack_id, us_per_request, leaf,
           coalesce(arg_max(k.layer, depth), 'other') AS layer
    FROM frames LEFT JOIN frame_layers k USING (frame) GROUP BY ALL
), summed AS (
    SELECT run_id, backend, test, connections, server, layer, sum(us_per_request) AS us_per_request,
           coalesce(sum(us_per_request) FILTER (WHERE k.kind = 'memory'), 0) AS memory_us
    FROM placed p LEFT JOIN leaf_kinds k ON regexp_matches(p.leaf, k.frame) GROUP BY ALL
)
SELECT *, 100 * us_per_request / sum(us_per_request) OVER (PARTITION BY run_id, backend, test, connections, server) AS percent
FROM summed;

-- CPU time by function: `self_us` in the function itself, `total_us` including everything it called.
CREATE OR REPLACE VIEW function_time AS
WITH calls AS (
    SELECT * EXCLUDE (frames), frames[-1] AS leaf, UNNEST(list_distinct(frames)) AS function FROM profiled_stacks
)
SELECT run_id, backend, test, connections, server, function, sum(us_per_request) AS total_us,
       coalesce(sum(us_per_request) FILTER (WHERE leaf = function), 0) AS self_us
FROM calls GROUP BY ALL;

-- Counts per request over the whole load: `task-clock` is CPU milliseconds, the rest are events and system calls.
-- On a Postgres route, sendto beyond the one that answers the client is a message to Postgres.
CREATE OR REPLACE VIEW request_counts AS
SELECT run_id, backend, test, connections, server, UNNEST(map_keys(per_request)) AS event, UNNEST(map_values(per_request)) AS per_request
FROM profiled_loads;
