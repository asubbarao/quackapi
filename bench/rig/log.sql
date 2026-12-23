-- The rig's log: five tables in the runner's database. Every row names its run, so any number can be traced to what made it.
CREATE TABLE IF NOT EXISTS runs (           -- one row per run: settings, machine, tool versions
    run_id VARCHAR PRIMARY KEY, started_at TIMESTAMPTZ, settings STRUCT(server_cpus VARCHAR, load_cpus VARCHAR, repeats INTEGER, seconds INTEGER),
    rig_commit VARCHAR, runner VARCHAR, machine VARCHAR, versions VARCHAR);
CREATE TABLE IF NOT EXISTS server_log (     -- one row per server and run: the exact command and build
    run_id VARCHAR, backend VARCHAR, server VARCHAR, started_at TIMESTAMPTZ, ready_at TIMESTAMPTZ, ready BOOLEAN,
    version VARCHAR, binary_sha256 VARCHAR, processes INTEGER, threads INTEGER, port INTEGER, start_command VARCHAR, output VARCHAR,
    PRIMARY KEY (run_id, backend, server));
ALTER TABLE server_log ADD COLUMN IF NOT EXISTS label VARCHAR;      -- which build this is, in words
CREATE TABLE IF NOT EXISTS call_starts (    -- one row per call, written before it starts; without a row in `calls` it is running or was cut off
    run_id VARCHAR, backend VARCHAR, test VARCHAR, connections INTEGER, server VARCHAR, repeat_no INTEGER, started_at TIMESTAMPTZ, port INTEGER, seconds INTEGER,
    PRIMARY KEY (run_id, backend, test, connections, server, repeat_no));
CREATE TABLE IF NOT EXISTS calls (          -- one row per call: the exact command, what the load generator said, and the CPU counters around it
    run_id VARCHAR, backend VARCHAR, test VARCHAR, connections INTEGER, server VARCHAR, repeat_no INTEGER, against VARCHAR,
    started_at TIMESTAMPTZ, load_started_at TIMESTAMPTZ, finished_at TIMESTAMPTZ, expected VARCHAR, load_command VARCHAR,
    sample_command VARCHAR, answer VARCHAR, load_cpus VARCHAR, load_json VARCHAR,
    server_before VARCHAR, server_after VARCHAR, machine_before VARCHAR, machine_after VARCHAR, server_output VARCHAR,
    PRIMARY KEY (run_id, backend, test, connections, server, repeat_no));
CREATE TABLE IF NOT EXISTS dispatches (     -- one row per statement the runner sent: the statement, its status and its error
    run_id VARCHAR, step VARCHAR, step_no INTEGER, backend VARCHAR, server VARCHAR, test VARCHAR, connections INTEGER, repeat_no INTEGER,
    status INTEGER, error VARCHAR, executable_sql VARCHAR, logged_at TIMESTAMPTZ DEFAULT current_timestamp);

-- One row per call, as numbers. Server CPU and memory come from /proc/<pid>/stat, the machine's from /proc/stat, in 10 ms ticks.
CREATE OR REPLACE VIEW measurements AS
WITH parsed AS (
    SELECT * EXCLUDE (load_json),
           from_json(load_json, '{"summary":{"total":"DOUBLE","slowest":"DOUBLE","sizePerRequest":"BIGINT"},"latencyPercentiles":"MAP(VARCHAR, DOUBLE)","statusCodeDistribution":"MAP(VARCHAR, BIGINT)","errorDistribution":"MAP(VARCHAR, BIGINT)"}') AS report,
           list_transform([server_before, server_after], lambda s: list_transform(string_split(s, ') ')[2:], lambda p: string_split(p, ' '))) AS processes,
           list_transform([machine_before, machine_after], lambda s: list_transform(string_split(s, chr(10)), lambda c: string_split(c, ' '))) AS cores,
           string_split(answer, chr(10)) AS lines, array_to_string(lines[:-2], chr(10)) AS body, lines[-1] AS sample_status
    FROM calls
), counted AS (
    SELECT *, report.statusCodeDistribution AS statuses, report.errorDistribution AS errors, report.summary.total AS load_s,
           list_transform(processes, lambda s: list_sum(list_transform(s, lambda f: f[12]::BIGINT + f[13]::BIGINT)) / 100) AS server_cpu_s,
           list_transform(cores, lambda s: list_filter(s, lambda c: list_contains(list_transform(string_split(load_cpus, ','), lambda n: concat('cpu', n)), c[1]))) AS load_cores,
           list_transform(load_cores, lambda s: list_sum(list_transform(s, lambda c: list_sum(c[2:9]::BIGINT[])))) AS load_ticks,
           list_transform(load_cores, lambda s: list_sum(list_transform(s, lambda c: c[5]::BIGINT + c[6]::BIGINT))) AS load_idle_ticks,
           list_transform(cores, lambda s: list_sum(list_transform(list_filter(s, lambda c: starts_with(c[1], 'cpu')), lambda c: c[9]::BIGINT))) AS steal_ticks
    FROM parsed
)
SELECT run_id, backend, test, connections, server, repeat_no, against, started_at, finished_at,
       statuses[expected] AS requests, requests / load_s AS rps,      -- correct answers only; oha's own figure also counts failures
       report.latencyPercentiles['p50'] * 1000 AS p50_ms, report.latencyPercentiles['p90'] * 1000 AS p90_ms, report.latencyPercentiles['p99'] * 1000 AS p99_ms,
       report.latencyPercentiles['p99.9'] * 1000 AS p999_ms, report.summary.slowest * 1000 AS max_ms, report.summary.sizePerRequest AS bytes_per_request,
       (server_cpu_s[2] - server_cpu_s[1]) * 1e6 / requests AS cpu_us_per_request, (server_cpu_s[2] - server_cpu_s[1]) / load_s AS server_cores_used,
       list_sum(list_transform(processes[2], lambda f: f[22]::BIGINT)) * 4096 / 1e6 AS memory_mb, memory_mb - list_sum(list_transform(processes[1], lambda f: f[22]::BIGINT)) * 4096 / 1e6 AS memory_growth_mb,
       1 - (load_idle_ticks[2] - load_idle_ticks[1]) / nullif(load_ticks[2] - load_ticks[1], 0) AS load_generator_busy,
       (steal_ticks[2] - steal_ticks[1]) / 100 AS stolen_cpu_s,       -- CPU time the host took away from this machine
       statuses, errors, sample_status,
       sample_status = expected AND map_keys(coalesce(statuses, MAP {expected: 1})) = [expected] AND cardinality(coalesce(errors, MAP {})) = 0 AS all_correct,
       CASE sample_status WHEN '422'            -- the wording of a rejection differs; the rejected fields must not
            THEN list_sort(list_transform(from_json(body, '{"detail":[{"loc":["VARCHAR"]}]}').detail, lambda d: array_to_string(d.loc, '.')))::VARCHAR
            ELSE coalesce(try_cast(body AS JSON)::VARCHAR, body) END AS comparable_answer,
       coalesce(started_at >= lag(finished_at) OVER (PARTITION BY run_id ORDER BY started_at), true) AS ran_alone, load_command
FROM counted;

-- Each server beside the one it is compared with. A difference counts only when the slowest repeat of one side beats the fastest
-- repeat of the other, and only when every check holds.
CREATE OR REPLACE VIEW comparison AS
WITH per_server AS (
    SELECT run_id, backend, test, connections, server, against, len(array_agg(repeat_no)) AS repeats,
           median(rps) AS rps, min(rps) AS slowest, max(rps) AS fastest, median(p50_ms) AS p50_ms, median(p99_ms) AS p99_ms,
           median(cpu_us_per_request) AS cpu_us, median(server_cores_used) AS server_cores, max(load_generator_busy) AS load_busy, max(stolen_cpu_s) AS stolen_cpu_s,
           array_agg(DISTINCT comparable_answer) AS answers, bool_and(all_correct) AS all_correct, bool_and(ran_alone) AS ran_alone
    FROM measurements GROUP BY ALL
)
SELECT s.run_id, s.backend, s.test, s.connections, s.server, round(s.rps) AS requests_per_s, round(s.rps / f.rps, 2) AS times_fastapi,
       CASE WHEN NOT (s.all_correct AND s.ran_alone AND f.all_correct AND s.answers = f.answers) THEN 'not valid'
            WHEN s.server = s.against THEN 'baseline'
            WHEN s.rps IS NULL THEN 'same answer'
            WHEN s.repeats < 3 THEN 'too few repeats'
            WHEN s.slowest > f.fastest THEN 'faster'
            WHEN s.fastest < f.slowest THEN 'slower'
            ELSE 'too close to call' END AS verdict,
       round(s.slowest) AS slowest_repeat, round(s.fastest) AS fastest_repeat, round(s.p50_ms, 2) AS p50_ms, round(s.p99_ms, 2) AS p99_ms,
       round(s.p99_ms / f.p99_ms, 2) AS p99_times_fastapi, round(s.cpu_us) AS cpu_us_per_request, round(s.server_cores, 2) AS server_cores_used,
       round(s.load_busy, 2) AS load_generator_busy, round(s.stolen_cpu_s, 2) AS stolen_cpu_s, s.repeats, s.all_correct, s.answers = f.answers AS same_answer, s.ran_alone
FROM per_server s
LEFT JOIN per_server f ON f.run_id = s.run_id AND f.backend = s.backend AND f.test = s.test AND f.connections = s.connections AND f.server = s.against
ORDER BY s.run_id, s.backend, s.test, s.connections, s.server;

-- Everything that went wrong, in the latest attempt at each run.
CREATE OR REPLACE VIEW problems AS
SELECT run_id, step, backend, server, test, connections, repeat_no, error AS problem
FROM (FROM dispatches QUALIFY logged_at = max(logged_at) OVER (PARTITION BY run_id)) WHERE status IS DISTINCT FROM 200
UNION ALL BY NAME
SELECT run_id, 'start' AS step, backend, server, concat('did not start: ', output) AS problem FROM server_log WHERE NOT ready
UNION ALL BY NAME
SELECT run_id, 'call' AS step, backend, server, test, connections, repeat_no,
       concat('expected ', expected, ', sample ', sample_status, ', load ', coalesce(statuses::VARCHAR, 'none'), ', errors ', coalesce(errors::VARCHAR, 'none')) AS problem
FROM (SELECT m.*, c.expected FROM measurements m JOIN calls c USING (run_id, backend, test, connections, server, repeat_no)) WHERE NOT all_correct
UNION ALL BY NAME
SELECT run_id, 'call' AS step, backend, server, test, connections, repeat_no, 'overlapped the call before it' AS problem FROM measurements WHERE NOT ran_alone;
