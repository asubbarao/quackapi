-- The results dashboard: one page per run, built from the rig's own tables, so it shows a new run as soon as its rows are there.
-- Load after log.sql and profile_log.sql, with tera and quickjs. SQL finds every number, templates/charts.tera draws them
-- (quickjs), templates/page.tera is the frame that the live view shares.
--   GET /             the latest run that compares with FastAPI (a tuning run does not: it gets a section on every page)
--   GET /?run=<id>    any other run
-- dashboard_files.sql points it at the Parquet copies instead, and dashboard_page.sql saves one run's page as a file.

-- One row per test and server that was measured under load: the medians over its repeats. Up to 12 repeats are kept one by one.
CREATE OR REPLACE VIEW server_speeds AS
WITH measured AS (
    SELECT *, contains(load_command, '--latency-correction') AS fixed_rate, CASE WHEN fixed_rate THEN p99_ms ELSE rps END AS shown,
           coalesce(list_sum(map_values(statuses)), 0) - requests + coalesce(list_sum(map_values(errors)), 0) AS failed
    FROM measurements WHERE rps IS NOT NULL
)
SELECT run_id, backend, test, connections, server, against, median(rps) AS rps, median(p50_ms) AS p50_ms, median(p90_ms) AS p90_ms, median(p99_ms) AS p99_ms,
       median(p999_ms) AS p999_ms, max(max_ms) AS max_ms, median(cpu_us_per_request) AS cpu_us, median(memory_mb) AS memory_mb, max(memory_growth_mb) AS memory_growth_mb,
       sum(failed) AS failed, sum(requests) AS requests, quantile_cont(shown, [0, 0.25, 0.5, 0.75, 1]) AS spread,
       CASE WHEN count(shown) <= 12 THEN array_agg(shown ORDER BY repeat_no) END AS repeats, first(load_command ORDER BY repeat_no) AS load_command
FROM measured GROUP BY ALL;

-- Each server beside FastAPI. The ratio, its 95% range and the verdict are `comparison`'s.
CREATE OR REPLACE VIEW speeds_against_fastapi AS
SELECT s.*, c.times_fastapi AS ratio, c.ratio_low, c.ratio_high, c.verdict, c.pairs_won, c.repeats AS repeats_done, c.failed_repeats, c.judged_on = 'p99 latency' AS fixed_rate
FROM server_speeds s JOIN comparison c USING (run_id, backend, test, connections, server)
WHERE NOT ends_with(server, ' threads');     -- a tuning run has no FastAPI beside each server

-- One row per quackapi build and test: its newest valid result. `build` is the commit it was built from.
CREATE OR REPLACE VIEW build_history AS
SELECT string_split(string_split(l.version, ', ')[1], ' ')[2] AS build, s.backend, s.test, s.connections,
       arg_max(s.ratio, r.started_at) AS ratio, arg_max(s.verdict, r.started_at) AS verdict, max_by(s.run_id, r.started_at) AS run_id,
       min(r.started_at) AS first_run_at, min(s.server) AS server
FROM speeds_against_fastapi s JOIN server_log l USING (run_id, backend, server) JOIN runs r USING (run_id)
WHERE s.server IN ('quackapi', 'quackapi candidate') AND s.verdict <> 'not valid' AND s.ratio IS NOT NULL
GROUP BY ALL;

-- How many request handlers suit each server: the newest tuning run, one row per test, server and total handlers.
CREATE OR REPLACE VIEW tuning AS
SELECT s.run_id, r.started_at, l.version, l.label, s.backend, s.test, s.connections, string_split(s.server, ', ')[1] AS server, l.processes * l.threads AS handlers, s.rps, s.p99_ms
FROM server_speeds s JOIN server_log l USING (run_id, backend, server) JOIN runs r USING (run_id)
WHERE ends_with(s.server, ' threads') AND NOT contains(s.load_command, '--latency-correction')
QUALIFY r.started_at = max(r.started_at) OVER ();

-- How far a run is, and why it is only preliminary. A problem that touches 1 measurement in 20 or fewer is not a reason.
CREATE OR REPLACE VIEW run_doubts AS
WITH facts AS (
    SELECT r.run_id, r.settings.repeats AS planned, max(m.repeat_no) AS done, nullif(regexp_extract(r.machine, 'CPU\(s\):\s+(\d+)', 1), '')::INTEGER AS cores,
           round(100 * avg((m.stolen_cpu_s > 0.1)::INTEGER)) AS robbed, round(100 * avg((m.load_generator_busy > 0.95)::INTEGER)) AS load_bound
    FROM runs r JOIN measurements m USING (run_id) GROUP BY ALL
)
SELECT run_id, planned, done, list_filter([
    CASE WHEN planned < 6 THEN concat('each test ran ', planned, ' times, which is too few to judge') END,
    CASE WHEN cores <= 4 THEN concat('the servers, the load and the database shared one ', cores, '-core machine') END,
    CASE WHEN robbed > 5 THEN concat('the host took CPU time away during ', robbed::INTEGER, '% of the measurements') END,
    CASE WHEN load_bound > 5 THEN concat('the load generator was at its limit in ', load_bound::INTEGER, '% of the measurements') END
], lambda reason: reason IS NOT NULL) AS doubts
FROM facts;

-- Everything one page shows, as one JSON document per run.
CREATE OR REPLACE VIEW dashboard_data AS
WITH tests_of_run AS (
    SELECT run_id, backend, test, connections, fixed_rate,
           array_agg({server: server, ratio: ratio, low: ratio_low, high: ratio_high, verdict: verdict, won: pairs_won, done: repeats_done, failed_repeats: failed_repeats, rps: rps, p50: p50_ms, p90: p90_ms, p99: p99_ms,
                      p999: p999_ms, max: max_ms, cpu: cpu_us, memory: memory_mb, growth: memory_growth_mb, failed: failed, requests: requests, spread: spread, repeats: repeats, command: load_command} ORDER BY server) AS servers,
           max(ratio) FILTER (WHERE server = 'quackapi') AS quackapi_ratio
    FROM speeds_against_fastapi GROUP BY ALL
), speed_tests AS (
    SELECT run_id, array_agg(t ORDER BY backend, fixed_rate, quackapi_ratio DESC, test, connections) AS tests FROM tests_of_run t GROUP BY ALL
), answer_tests AS (
    SELECT run_id, array_agg({backend: backend, test: test, server: server, verdict: verdict} ORDER BY test, backend, server) AS answers
    FROM comparison WHERE requests_per_s IS NULL AND starts_with(server, 'quackapi') GROUP BY ALL
), servers_of_run AS (
    SELECT run_id, array_agg({server: server, version: version, label: label} ORDER BY server) AS servers
    FROM (SELECT DISTINCT run_id, server, version, label FROM server_log) GROUP BY ALL
), problems_of_run AS (
    SELECT run_id, array_agg({step: step, backend: backend, server: server, test: test, problem: problem}) AS problems
    FROM (SELECT DISTINCT run_id, step, backend, server, test, problem FROM problems) GROUP BY ALL
), history AS (
    SELECT array_agg(h ORDER BY first_run_at, server, build) AS history FROM build_history h
), newest_profiles AS (                         -- where the time goes was measured in runs of its own
    FROM layer_time JOIN runs USING (run_id) SELECT layer_time.*, started_at
    QUALIFY started_at = max(started_at) OVER (PARTITION BY backend, test, connections)
), profiled AS (
    SELECT array_agg({run: p.run_id, version: l.version, backend: p.backend, test: p.test, connections: p.connections, layer: p.layer, us: p.us_per_request}) AS profile
    FROM newest_profiles p JOIN server_log l USING (run_id, backend, server)
), tuned AS (
    SELECT array_agg(t ORDER BY backend, test, connections, server, handlers) AS tuning FROM tuning t
), other_runs AS (
    SELECT array_agg({run: run_id, started: strftime(started_at, '%-d %b %Y, %H:%M')} ORDER BY started_at DESC) AS runs FROM runs SEMI JOIN speed_tests USING (run_id)
)
SELECT r.run_id, r.started_at, to_json({run: r.run_id, started: strftime(timezone('UTC', r.started_at), '%-d %b %Y, %H:%M UTC'), settings: r.settings, machine: r.machine, versions: r.versions,
       rig: r.rig_commit, planned: d.planned, done: d.done, doubts: d.doubts, servers: s.servers, tests: t.tests, answers: a.answers, problems: p.problems, history: h.history, profile: f.profile, tuning: u.tuning, runs: o.runs}) AS data
FROM runs r JOIN speed_tests t USING (run_id) JOIN run_doubts d USING (run_id) JOIN servers_of_run s USING (run_id)
LEFT JOIN answer_tests a USING (run_id) LEFT JOIN problems_of_run p USING (run_id)
CROSS JOIN history h CROSS JOIN profiled f CROSS JOIN tuned u CROSS JOIN other_runs o;

-- `nav` holds the links that only work when quackapi serves the page; dashboard_page.sql leaves them out of the saved copy.
CREATE OR REPLACE VIEW dashboard_pages AS
WITH drawn AS (
    SELECT run_id, started_at, quickjs(tera_render('charts.tera', {data: data::VARCHAR}::JSON, autoescape := false, template_path := 'templates/*.tera')) AS body
    FROM dashboard_data
)
SELECT run_id, started_at, body, '<a href="/" aria-current="page">Results</a><a href="/live">Live</a>' AS nav FROM drawn;

CREATE OR REPLACE ROUTE dashboard GET '/' EMPTY STATUS 404 BODY '{"detail":"No finished run with that name"}'
  PARAM run VARCHAR DEFAULT ''
  AS WITH picked AS (
      SELECT run_id FROM runs SEMI JOIN speeds_against_fastapi USING (run_id)
      WHERE run_id = coalesce(nullif($run, ''), run_id) QUALIFY row_number() OVER (ORDER BY started_at DESC) = 1
  )
  SELECT tera_render('page.tera', {title: 'Quackapi against FastAPI', nav: nav, body: body}::JSON, autoescape := false, template_path := 'templates/*.tera') AS html
  FROM dashboard_pages SEMI JOIN picked USING (run_id);
