-- Watch a run while it happens, at http://127.0.0.1:8200/live. Load before rig.sql, in the same runner, then serve.sql.
-- The runner samples every server twice a second into live_samples (and live_inside) and draws the page from those tables.
-- What the page shows, for the newest run. Lines are cut where a server was idle, so a pause is a gap and not a slope.
CREATE OR REPLACE VIEW live_recent AS
SELECT r.*, epoch(r.sampled_at - max(r.sampled_at) OVER ()) AS seconds_ago,
       concat(backend, ' ', server, ' ', sum((NOT under_load)::INTEGER) OVER (PARTITION BY backend, server ORDER BY r.sampled_at)) AS stretch,
       CASE server WHEN 'quackapi' THEN 'var(--quackapi)' WHEN 'quackapi candidate' THEN 'var(--candidate)' WHEN 'fastapi sync' THEN 'var(--other)' ELSE 'var(--fastapi)' END AS color
FROM live_rates r SEMI JOIN (SELECT max_by(run_id, started_at) AS run_id FROM runs) USING (run_id)
WHERE r.sampled_at > current_timestamp - INTERVAL 2 MINUTE;

CREATE OR REPLACE VIEW live_charts AS
WITH points AS (
    SELECT stretch, color, seconds_ago, UNNEST([
        {place: 1, title: 'Requests per second, log scale', log: true, value: rps, tip: format('{:,.0f} requests/s', rps)},
        {place: 2, title: 'Mean latency in ms, log scale', log: true, value: mean_ms, tip: format('{:.2f} ms', mean_ms)},
        {place: 3, title: 'CPU cores used', log: false, value: cores_used, tip: format('{:.2f} cores', cores_used)},
        {place: 4, title: 'Memory, MB', log: false, value: memory_mb, tip: format('{:,.0f} MB', memory_mb)}], recursive := true), server, backend
    FROM live_recent WHERE under_load
), lines AS (
    SELECT place, title, log, max(value) AS highest,
           {type: 'line', color: color, stroke_width: 2, tooltips: true, tooltip_labels: array_agg(concat(server, ', ', backend, ': ', tip) ORDER BY seconds_ago),
            data: array_agg({x: round(seconds_ago, 1), y: value} ORDER BY seconds_ago)} AS series
    FROM points WHERE value > 0 GROUP BY place, title, log, stretch, color, server, backend
)
SELECT place, title, regexp_replace(kuva_render({width: 500, height: 210, series: array_agg(series), theme: {background: 'none', text_color: 'var(--quiet)', axis_color: 'var(--rule)', tick_color: 'var(--rule)', grid_color: 'var(--rule)'},
           font: {tick_size: 12, label_size: 12}, grid: {axis_line: 'open'}, x_axis: {name: 'seconds ago', min: -120, max: 0, tick_step: 30, tick_format: 'integer'}, y_axis: {log: log, min: CASE WHEN NOT log THEN 0 END, max: CASE WHEN NOT log THEN max(highest) * 1.1 END}}::JSON::VARCHAR),
           'width="([0-9.]+)" height="([0-9.]+)"', 'viewBox="0 0 \1 \2"') AS svg      -- so the page can scale it
FROM lines GROUP BY place, title, log;

CREATE OR REPLACE VIEW live_page AS
WITH latest AS (
    SELECT max_by(run_id, started_at) AS run_id FROM runs
), servers_now AS (
    SELECT array_agg({server: server, backend: backend, color: color, state: CASE WHEN under_load THEN 'under load' ELSE 'idle' END, rps: coalesce(format('{:,.0f}', rps), '–'), mean_ms: coalesce(format('{:.2f}', mean_ms), '–'),
                      connections: connections, waiting: waiting, cores: format('{:.2f}', cores_used), memory: format('{:,.0f}', memory_mb), threads: concat(running_threads, ' of ', threads)} ORDER BY backend, server) AS servers,
           strftime(timezone('UTC', max(sampled_at)), '%H:%M:%S') AS sampled
    FROM (FROM live_recent QUALIFY row_number() OVER (PARTITION BY backend, server ORDER BY sampled_at DESC) = 1)
), charts AS (
    SELECT array_agg(c ORDER BY place) AS charts FROM live_charts c
), finished AS (
    SELECT array_agg({test: test, backend: backend, connections: connections, server: server, repeat_no: repeat_no, rps: format('{:,.0f}', rps), p50: format('{:.2f}', p50_ms), p99: format('{:.2f}', p99_ms),
                      cpu: format('{:,.0f}', cpu_us_per_request), result: CASE WHEN all_correct THEN 'all correct' ELSE 'errors' END, css: CASE WHEN all_correct THEN 'quiet' ELSE 'error' END} ORDER BY finished_at DESC)[:12] AS calls,
           count(m) AS calls_done
    FROM measurements m SEMI JOIN latest USING (run_id)
), running AS (                                 -- started and not finished; an old one was cut off
    SELECT array_agg({test: test, backend: backend, connections: connections, server: server, repeat_no: repeat_no} ORDER BY started_at DESC)[:1] AS running
    FROM call_starts s SEMI JOIN latest USING (run_id) ANTI JOIN calls c USING (run_id, backend, test, connections, server, repeat_no)
    WHERE started_at > current_timestamp - to_seconds(seconds + 60)
), inside AS (
    SELECT array_agg({server: server, backend: backend, workers: said.servers[1], requests: coalesce(said.requests[:12], []), routes: coalesce(said.routes, []), memory: list_transform(coalesce(said.memory, []), lambda m: {tag: lower(replace(m.tag, '_', ' ')), mb: format('{:.1f}', m.bytes / 1e6)}),
                      status: status, error: error} ORDER BY sampled_at DESC)[:1] AS inside
    FROM live_inside_now SEMI JOIN latest USING (run_id) WHERE sampled_at > current_timestamp - INTERVAL 3 SECOND
), wrong AS (
    SELECT array_agg({test: test, server: server, backend: backend, problem: left(problem, 300)})[:8] AS problems FROM problems SEMI JOIN latest USING (run_id)
)
SELECT tera_render('live_now.tera', {run_id: run_id, sampled: coalesce(sampled, 'not yet'), calls_done: calls_done, running: coalesce(running, []), servers: coalesce(servers, []), charts: coalesce(charts, []), calls: coalesce(calls, []),
                                     inside: coalesce(inside, []), problems: coalesce(problems, [])}::JSON, template_path := 'templates/*.tera') AS html
FROM latest CROSS JOIN servers_now CROSS JOIN charts CROSS JOIN finished CROSS JOIN running CROSS JOIN inside CROSS JOIN wrong;

-- The statements of one sample: one for every server from outside, then one for each Quackapi under load when LIVE=inside.
CREATE OR REPLACE VIEW live_statements AS
SELECT 1 AS place, tera_render('live_outside.tera', s::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql FROM settings s
UNION ALL BY NAME
SELECT 2 AS place, tera_render('live_inside.tera', l::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
FROM server_log l SEMI JOIN (FROM live_recent QUALIFY row_number() OVER (PARTITION BY backend, server ORDER BY sampled_at DESC) = 1 AND under_load) r USING (run_id, backend, server)
WHERE getenv('LIVE') = 'inside' AND starts_with(l.server, 'quackapi');

CREATE OR REPLACE STREAM live_sampler GET '/live/sampler' WITH (interval = '500ms') AS
SELECT receipt.status, receipt.error FROM (SELECT array_agg(quackapi_selfdispatch(executable_sql) ORDER BY place) AS receipts FROM live_statements) CROSS JOIN UNNEST(receipts) AS u(receipt);

CREATE OR REPLACE STREAM live_events GET '/live/events' WITH (interval = '1s') AS SELECT html FROM live_page;

CREATE OR REPLACE ROUTE live_page GET '/live' AS
SELECT tera_render('page.tera', {title: 'Quackapi benchmark, live', nav: '<a href="/">Results</a><a href="/live" aria-current="page">Live</a>', body: tera_render('live_page.tera', '{}'::JSON, autoescape := false, template_path := 'templates/*.tera')}::JSON,
                   autoescape := false, template_path := 'templates/*.tera') AS html;
