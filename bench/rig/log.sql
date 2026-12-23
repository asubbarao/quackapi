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

-- One row per repeat: the server and the one it is compared with, measured one right after the other, so noise on the machine hits both.
-- `ratio` is above 1 when the server did better: in requests per second, or in 99th percentile latency where a test fixes the request rate.
CREATE OR REPLACE VIEW pairs AS
SELECT s.*, f.comparable_answer AS against_answer, s.all_correct AND s.ran_alone AS good, f.all_correct AND f.ran_alone AS against_good,
       CASE WHEN contains(s.load_command, '--latency-correction') THEN 'p99 latency' ELSE 'requests per second' END AS judged_on,
       CASE WHEN good AND against_good THEN CASE judged_on WHEN 'p99 latency' THEN f.p99_ms / s.p99_ms ELSE s.rps / f.rps END END AS ratio,
       CASE WHEN good AND against_good THEN s.p99_ms / f.p99_ms END AS p99_ratio
FROM measurements s
LEFT JOIN measurements f ON f.run_id = s.run_id AND f.backend = s.backend AND f.test = s.test AND f.connections = s.connections AND f.repeat_no = s.repeat_no AND f.server = s.against;

-- Each server beside the one it is compared with. `times_fastapi` is the median ratio of the pairs, and `ratio_low` to `ratio_high` its
-- 95% range, read off the sorted ratios (a sign test), so it assumes nothing about how they are spread. The verdict is 'faster' or 'slower'
-- only when that range leaves out 1. A failed repeat is left out and counted; more than 1 in 20 makes the result not valid.
CREATE OR REPLACE VIEW comparison AS
WITH per_server AS (
    SELECT run_id, backend, test, connections, server, against, judged_on, len(array_agg(repeat_no)) AS repeats, count(ratio) AS pairs,
           count_if(good IS DISTINCT FROM true) AS failed_repeats, count_if(against_good IS DISTINCT FROM true) AS against_failed_repeats,
           array_agg(ratio ORDER BY ratio) FILTER (ratio IS NOT NULL) AS ratios, greatest(1, floor(count(ratio) / 2 - 0.98 * sqrt(count(ratio))))::INTEGER AS low_rank,
           median(ratio) AS ratio, median(p99_ratio) AS p99_ratio, count_if(ratio > 1) / nullif(count(ratio), 0) AS pairs_won,
           median(rps) AS rps, min(rps) AS slowest, max(rps) AS fastest, quantile_cont(rps, 0.25) AS lower_quarter, quantile_cont(rps, 0.75) AS upper_quarter,
           median(p50_ms) AS p50_ms, median(p99_ms) AS p99_ms, median(cpu_us_per_request) AS cpu_us, median(server_cores_used) AS server_cores,
           median(load_generator_busy) AS load_busy, max(stolen_cpu_s) AS stolen_cpu_s,
           array_agg(DISTINCT comparable_answer ORDER BY comparable_answer) AS answers, array_agg(DISTINCT against_answer ORDER BY against_answer) AS against_answers,
           bool_and(all_correct) AS all_correct, bool_and(ran_alone) AS ran_alone
    FROM pairs GROUP BY ALL
)
SELECT run_id, backend, test, connections, server, round(rps) AS requests_per_s, round(ratio, 2) AS times_fastapi,
       round(ratios[low_rank], 2) AS ratio_low, round(ratios[-low_rank], 2) AS ratio_high,
       CASE WHEN answers IS DISTINCT FROM against_answers OR greatest(failed_repeats, against_failed_repeats) > repeats / 20 THEN 'not valid'
            WHEN server = against THEN 'baseline'
            WHEN rps IS NULL THEN 'same answer'
            WHEN pairs < 6 THEN 'too few repeats'
            WHEN ratios[low_rank] > 1 THEN 'faster'
            WHEN ratios[-low_rank] < 1 THEN 'slower'
            ELSE 'too close to call' END AS verdict,
       judged_on, round(pairs_won, 2) AS pairs_won, repeats, failed_repeats,
       round(slowest) AS slowest_repeat, round(lower_quarter) AS lower_quarter, round(upper_quarter) AS upper_quarter, round(fastest) AS fastest_repeat,
       round(p50_ms, 2) AS p50_ms, round(p99_ms, 2) AS p99_ms, round(p99_ratio, 2) AS p99_times_fastapi, round(cpu_us) AS cpu_us_per_request,
       round(server_cores, 2) AS server_cores_used, round(load_busy, 2) AS load_generator_busy, round(stolen_cpu_s, 2) AS stolen_cpu_s,
       all_correct, answers = against_answers AS same_answer, ran_alone
FROM per_server ORDER BY run_id, backend, test, connections, server;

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
