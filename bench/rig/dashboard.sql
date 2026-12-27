-- The results dashboard: one page per run, built from the rig's own tables, so it shows a new run as soon as its rows are there.
-- Load after log.sql and profile_log.sql, with tera and quickjs. SQL finds every number, templates/charts.tera draws them
-- (quickjs), templates/page.tera is the frame that the live view shares.
--   GET /             the latest run that compares with FastAPI (a tuning run does not: it gets a section on every page)
--   GET /?run=<id>    any other run
-- dashboard_files.sql points it at the Parquet copies instead, and dashboard_page.sql saves one run's page as a file.
.read fixes.sql

-- One row per test and server that was measured under load: the medians over its repeats. Up to 12 repeats are kept one by one.
CREATE OR REPLACE VIEW server_speeds AS
WITH measured AS (
    SELECT *, contains(load_command, '--latency-correction') AS fixed_rate, CASE WHEN fixed_rate THEN p99_ms ELSE rps END AS shown,
           coalesce(list_sum(map_values(statuses)), 0) - requests + coalesce(list_sum(map_values(errors)), 0) AS failed
    FROM measurements WHERE rps IS NOT NULL
)
SELECT run_id, backend, test, connections, server, against, median(rps) AS rps, median(p50_ms) AS p50_ms, median(p90_ms) AS p90_ms, median(p99_ms) AS p99_ms,
       median(p999_ms) AS p999_ms, max(max_ms) AS max_ms, median(cpu_us_per_request) AS cpu_us, median(memory_mb) AS memory_mb, max(memory_growth_mb) AS memory_growth_mb,
       sum(failed) AS failed, sum(requests) AS requests, max(finished_at) AS finished_at, quantile_cont(shown, [0, 0.25, 0.5, 0.75, 1]) AS spread,
       CASE WHEN count(shown) <= 12 THEN array_agg(shown ORDER BY repeat_no) END AS repeats, first(load_command ORDER BY repeat_no) AS load_command
FROM measured GROUP BY ALL;

-- Each server beside FastAPI. The ratio, its 95% range and the verdict are `comparison`'s; `course` is the ratio of every repeat, in order.
CREATE OR REPLACE VIEW speeds_against_fastapi AS
SELECT s.*, course, c.times_fastapi AS ratio, c.ratio_low, c.ratio_high, c.verdict, c.pairs_won, c.repeats AS repeats_done, c.failed_repeats, c.judged_on = 'p99 latency' AS fixed_rate
FROM server_speeds s JOIN comparison c USING (run_id, backend, test, connections, server)
LEFT JOIN (SELECT run_id, backend, test, connections, server, array_agg(round(ratio, 2) ORDER BY repeat_no) AS course FROM pairs WHERE ratio IS NOT NULL GROUP BY ALL) USING (run_id, backend, test, connections, server)
WHERE NOT ends_with(server, ' threads');     -- a tuning run has no FastAPI beside each server

-- The full runs in order: every test at least 50 times, against FastAPI. Small runs answer one question each and are left out.
CREATE OR REPLACE VIEW milestones AS
WITH results AS (
    SELECT s.* REPLACE (max(s.finished_at) OVER (PARTITION BY s.run_id) AS finished_at), r.started_at, string_split(string_split(l.version, ', ')[1], ' ')[2] AS build
    FROM speeds_against_fastapi s JOIN runs r USING (run_id) JOIN server_log l USING (run_id, backend, server)
    WHERE starts_with(s.server, 'quackapi') AND NOT s.fixed_rate AND s.repeats_done >= 50 AND s.verdict <> 'not valid' AND s.ratio IS NOT NULL
)
SELECT *, dense_rank() OVER (ORDER BY started_at, server) AS milestone FROM results;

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
                      p999: p999_ms, max: max_ms, cpu: cpu_us, memory: memory_mb, growth: memory_growth_mb, failed: failed, requests: requests, spread: spread, repeats: repeats, course: CASE WHEN starts_with(server, 'quackapi') THEN course END, command: load_command} ORDER BY server) AS servers,
           max(ratio) FILTER (WHERE starts_with(server, 'quackapi')) AS quackapi_ratio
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
), milestones_counted AS (
    SELECT milestone, run_id, build, strftime(timezone('UTC', finished_at), '%-d %b') AS day, min(repeats_done) AS repeats, count(ratio) AS tests,
           count_if(verdict = 'faster') AS faster, count_if(verdict = 'slower') AS slower
    FROM milestones GROUP BY ALL
), milestone_list AS (
    SELECT array_agg(m ORDER BY milestone) AS milestones FROM milestones_counted m
), journeys AS (                                -- one test through all full runs
    SELECT backend, test, connections, array_agg({milestone: milestone, ratio: round(ratio, 2), verdict: verdict, rps: round(rps)} ORDER BY milestone) AS steps
    FROM milestones GROUP BY ALL
), journey_list AS (
    SELECT array_agg(j ORDER BY backend, test, connections) AS journeys FROM journeys j
), changes AS (                                 -- what each fix did, test by test
    SELECT f.*, r.started_at, strftime(timezone('UTC', r.started_at), '%-d %b') AS day, max(e.repeats) AS repeats,
           array_agg({backend: e.backend, test: e.test, connections: e.connections, unit: e.unit, gain: round(e.gain, 3), low: round(e.gain_low, 2), high: round(e.gain_high, 2), verdict: e.verdict,
                      value_before: e.value_before, value_after: e.value_after, ratio_before: e.ratio_before, ratio_after: e.ratio_after} ORDER BY e.gain DESC) AS effects
    FROM fixes f JOIN fix_effects e USING (run_id) JOIN runs r USING (run_id) GROUP BY ALL
), change_list AS (
    SELECT array_agg(c ORDER BY started_at) AS changes FROM changes c
), newest_profiles AS (                         -- where the time goes was measured in runs of its own
    FROM layer_time JOIN runs USING (run_id) SELECT layer_time.*, started_at
    QUALIFY started_at = max(started_at) OVER (PARTITION BY backend)
), profiled AS (
    SELECT array_agg({run: p.run_id, version: l.version, build: l.label, server: p.server, backend: p.backend, test: p.test, connections: p.connections, layer: p.layer, us: p.us_per_request}) AS profile
    FROM newest_profiles p JOIN server_log l USING (run_id, backend, server)
), newest_flames AS (                          -- boxes narrower than 1 part in 400 are left out: nobody can point at them
    FROM flame_boxes JOIN runs USING (run_id) SELECT flame_boxes.*, started_at
    WHERE width_us > total_us / 400
    QUALIFY started_at = max(started_at) OVER (PARTITION BY backend)
), flames AS (
    SELECT b.backend, b.test, b.connections, b.server, l.version, l.label AS build, b.total_us,
           array_agg({d: depth, x: round(starts_us, 1), w: round(width_us, 1), n: frame, l: layer} ORDER BY depth, starts_us) AS boxes
    FROM newest_flames b JOIN server_log l USING (run_id, backend, server) GROUP BY ALL
), flame_list AS (
    SELECT array_agg(f ORDER BY backend, test, connections, server DESC) AS flames FROM flames f
), parts AS (
    SELECT array_agg(g ORDER BY place) AS groups FROM layer_groups g
), tuned AS (
    SELECT array_agg(t ORDER BY backend, test, connections, server, handlers) AS tuning FROM tuning t
), other_runs AS (
    SELECT array_agg({run: run_id, started: strftime(started_at, '%-d %b %Y, %H:%M')} ORDER BY started_at DESC) AS runs FROM runs SEMI JOIN speed_tests USING (run_id)
)
SELECT r.run_id, r.started_at, to_json({run: r.run_id, started: strftime(timezone('UTC', r.started_at), '%-d %b %Y, %H:%M UTC'), settings: r.settings, machine: r.machine, versions: r.versions,
       rig: r.rig_commit, planned: d.planned, done: d.done, doubts: d.doubts, servers: s.servers, tests: t.tests, answers: a.answers, problems: p.problems, milestones: h.milestones, journeys: j.journeys, changes: c.changes, flames: x.flames, groups: g.groups, profile: f.profile, tuning: u.tuning, runs: o.runs}) AS data
FROM runs r JOIN speed_tests t USING (run_id) JOIN run_doubts d USING (run_id) JOIN servers_of_run s USING (run_id)
LEFT JOIN answer_tests a USING (run_id) LEFT JOIN problems_of_run p USING (run_id)
CROSS JOIN milestone_list h CROSS JOIN journey_list j CROSS JOIN change_list c CROSS JOIN flame_list x CROSS JOIN parts g CROSS JOIN profiled f CROSS JOIN tuned u CROSS JOIN other_runs o;

-- `nav` holds the links that only work when quackapi serves the page; dashboard_page.sql leaves them out of the saved copy.
CREATE OR REPLACE VIEW dashboard_pages AS
WITH drawn AS (
    SELECT run_id, started_at, concat(quickjs(tera_render('charts.tera', {data: data::VARCHAR}::JSON, autoescape := false, template_path := 'templates/*.tera')),
                                       tera_render('results_client.tera', '{}'::JSON, autoescape := false, template_path := 'templates/*.tera')) AS body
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
