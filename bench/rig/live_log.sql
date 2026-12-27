-- The live view's tables: what each server is doing during a run, once a second. Kept with the run, like `calls`.
-- live_samples is read from outside, from the kernel, the same way for every server and at no cost to it.
CREATE TABLE IF NOT EXISTS live_samples (
    run_id VARCHAR, backend VARCHAR, server VARCHAR, sampled_at TIMESTAMPTZ,
    connections INTEGER, waiting INTEGER,                  -- open connections, and those with a request the server has not read yet
    segments_in BIGINT, bytes_out BIGINT,                  -- counters of the open connections; a request of the rig is one segment
    cpu_ticks BIGINT, memory_bytes BIGINT, threads INTEGER,
    PRIMARY KEY (run_id, backend, server, sampled_at));
-- What the kernel said, as text, until it is turned into rows of live_samples.
CREATE SEQUENCE IF NOT EXISTS live_readings;
CREATE TABLE IF NOT EXISTS live_raw (reading BIGINT DEFAULT nextval('live_readings'), read_at TIMESTAMPTZ DEFAULT current_timestamp, content VARCHAR);
-- live_inside is what a Quackapi says about itself, asked over HTTP. Only with LIVE=inside, because answering costs it some CPU.
CREATE TABLE IF NOT EXISTS live_inside (
    run_id VARCHAR, backend VARCHAR, server VARCHAR, sampled_at TIMESTAMPTZ, status INTEGER, error VARCHAR, answer VARCHAR);

-- live_stacks is where a Quackapi spends its CPU time right now: one second of samples. Only with LIVE=flame, because taking them slows the server.
CREATE TABLE IF NOT EXISTS live_stacks (
    run_id VARCHAR, backend VARCHAR, server VARCHAR, sampled_at TIMESTAMPTZ, stacks STRUCT(frames VARCHAR[], samples BIGINT)[]);

-- Names as people write them.
CREATE OR REPLACE MACRO shown_name(name) AS replace(replace(replace(replace(replace(replace(replace(name, 'quackapi candidate', 'Quackapi, new build'), 'quackapi', 'Quackapi'), 'fastapi', 'FastAPI'), 'duckdb', 'DuckDB'), 'postgres', 'Postgres'), 'mysql', 'MySQL'), 'sqlite', 'SQLite');

-- Counters as rates, against the sample before. A connection set that was replaced in between starts from zero again.
CREATE OR REPLACE VIEW live_rates AS
WITH paired AS (
    SELECT *, epoch(sampled_at - lag(sampled_at) OVER w) AS seconds, segments_in - lag(segments_in) OVER w AS segments, bytes_out - lag(bytes_out) OVER w AS bytes,
           cpu_ticks - lag(cpu_ticks) OVER w AS ticks
    FROM live_samples WINDOW w AS (PARTITION BY run_id, backend, server ORDER BY sampled_at)
)
SELECT run_id, backend, server, sampled_at, connections, waiting, CASE WHEN segments >= 0 THEN segments / seconds END AS rps,
       CASE WHEN bytes >= 0 THEN bytes / 1e6 / seconds END AS mb_per_s, ticks / 100 / seconds AS cores_used, cores_used > 0.1 AS under_load,
       CASE WHEN under_load THEN connections * 1000 / nullif(rps, 0) END AS mean_ms,     -- every connection always has one request open
       memory_bytes / 1e6 AS memory_mb, threads
FROM paired;

-- What a Quackapi said last, as columns.
CREATE OR REPLACE VIEW live_inside_now AS
SELECT * EXCLUDE (answer), from_json(answer, '[{"servers":[{"port":"INTEGER","worker_threads":"BIGINT","busy_workers":"BIGINT","open_connections":"BIGINT","waiting_requests":"BIGINT","rejected_connections":"BIGINT"}],"requests":[{"request_id":"VARCHAR","method":"VARCHAR","path":"VARCHAR","route_name":"VARCHAR","stage":"VARCHAR","age_ms":"DOUBLE","sql":"VARCHAR"}],"routes":[{"route_name":"VARCHAR","requests":"BIGINT","requests_per_sec":"DOUBLE","client_errors":"BIGINT","server_errors":"BIGINT","p50_ms":"DOUBLE","p99_ms":"DOUBLE","max_ms":"DOUBLE"}],"memory":[{"tag":"VARCHAR","bytes":"BIGINT"}]}]')[1] AS said
FROM live_inside QUALIFY row_number() OVER (PARTITION BY run_id, backend, server ORDER BY sampled_at DESC) = 1;

-- The newest samples of a server, in the shape that flame_layout reads. The unit is 1 sample, not a time.
CREATE OR REPLACE VIEW live_stacks_now AS
WITH newest AS (
    FROM live_stacks SEMI JOIN (SELECT max_by(run_id, started_at) AS run_id FROM runs) USING (run_id) QUALIFY row_number() OVER (ORDER BY sampled_at DESC) = 1
), split AS (
    SELECT run_id, backend, server, sampled_at, UNNEST(stacks, recursive := true), generate_subscripts(stacks, 1) AS stack_id FROM newest
)
SELECT run_id, backend, strftime(timezone('UTC', sampled_at), '%H:%M:%S') AS test, 0 AS connections, server, 0 AS repeat_no, samples, stack_id, samples::DOUBLE AS us_per_request,
       list_transform(frames, lambda f: regexp_replace(replace(f, '(anonymous namespace)', 'anon'), '[(\[].*$', '')) AS frames
FROM split;
