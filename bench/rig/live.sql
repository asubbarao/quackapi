-- Watch a run while it happens, at http://127.0.0.1:8200/live. Load before rig.sql, in the same runner, then serve.sql.
-- The runner reads the kernel once a second into live_raw, turns that into live_samples, and draws the page from there.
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
           array_agg({x: round(seconds_ago, 1), y: value} ORDER BY seconds_ago) AS data,
           [{type: 'line', color: color, stroke_width: 2, data: data}::JSON,          -- kuva names points only in a scatter, so each line has its points on top
            {type: 'scatter', color: color, size: 2.5, tooltips: true, tooltip_labels: array_agg(concat(shown_name(server), ', ', shown_name(backend), ': ', tip) ORDER BY seconds_ago), data: data}::JSON] AS series
    FROM points WHERE value > 0 GROUP BY place, title, log, stretch, color, server, backend
)
SELECT place, title, regexp_replace(kuva_render({width: 500, height: 210, series: flatten(array_agg(series)), theme: {background: 'none', text_color: 'var(--quiet)', axis_color: 'var(--rule)', tick_color: 'var(--rule)', grid_color: 'var(--rule)'},
           font: {tick_size: 12, label_size: 12}, grid: {axis_line: 'open'}, x_axis: {name: 'seconds ago', min: -120, max: 0, tick_step: 30, tick_format: 'integer'}, y_axis: {log: log, min: CASE WHEN NOT log THEN 0 END, max: CASE WHEN NOT log THEN max(highest) * 1.1 END}}::JSON::VARCHAR),
           'width="([0-9.]+)" height="([0-9.]+)"', 'viewBox="0 0 \1 \2"') AS svg      -- so the page can scale it
FROM lines GROUP BY place, title, log;

CREATE OR REPLACE VIEW live_page AS
WITH latest AS (
    SELECT max_by(run_id, started_at) AS run_id FROM runs
), servers_now AS (
    SELECT array_agg({server: shown_name(server), backend: shown_name(backend), color: color, state: CASE WHEN under_load THEN 'under load' ELSE 'idle' END, rps: coalesce(format('{:,.0f}', rps), '–'), mean_ms: coalesce(format('{:.2f}', mean_ms), '–'),
                      connections: connections, waiting: waiting, cores: format('{:.2f}', cores_used), memory: format('{:,.0f}', memory_mb), threads: threads} ORDER BY backend, server) AS servers,
           strftime(timezone('UTC', max(sampled_at)), '%H:%M:%S') AS sampled
    FROM (FROM live_recent QUALIFY row_number() OVER (PARTITION BY backend, server ORDER BY sampled_at DESC) = 1)
), charts AS (
    SELECT array_agg(c ORDER BY place) AS charts FROM live_charts c
), so_far AS (                                  -- the median over the repeats that are in
    SELECT backend, test, connections, server, median(ratio) AS ratio FROM pairs SEMI JOIN latest USING (run_id) WHERE server <> against GROUP BY ALL
), finished AS (
    SELECT array_agg({test: test, backend: shown_name(backend), connections: connections, server: shown_name(server), color: s.color, so_far: coalesce(format('{:.2f}×', f.ratio), ''), repeat_no: repeat_no, rps: format('{:,.0f}', rps), p50: format('{:.2f}', p50_ms), p99: format('{:.2f}', p99_ms),
                      cpu: format('{:,.0f}', cpu_us_per_request), result: CASE WHEN all_correct THEN 'all correct' ELSE 'errors' END, css: CASE WHEN all_correct THEN 'quiet' ELSE 'error' END} ORDER BY finished_at DESC)[:12] AS calls,
           count(m) AS calls_done
    FROM measurements m SEMI JOIN latest USING (run_id) LEFT JOIN so_far f USING (backend, test, connections, server) LEFT JOIN (SELECT DISTINCT server, color FROM live_recent) s USING (server)
), running AS (                                 -- started and not finished; an old one was cut off
    SELECT array_agg({test: concat(upper(test[1]), test[2:]), backend: shown_name(backend), connections: connections, server: shown_name(server), repeat_no: repeat_no, repeats: r.settings.repeats, done: 100 * (repeat_no - 1) / r.settings.repeats} ORDER BY s.started_at DESC)[:1] AS running
    FROM call_starts s JOIN (SELECT run_id, settings FROM runs) r USING (run_id) SEMI JOIN latest USING (run_id) ANTI JOIN calls c USING (run_id, backend, test, connections, server, repeat_no)
    WHERE started_at > current_timestamp - to_seconds(seconds + 60)
), inside AS (
    SELECT array_agg({server: server, backend: backend, workers: said.servers[1], requests: coalesce(said.requests[:12], []), routes: coalesce(said.routes, []), memory: list_transform(coalesce(said.memory, []), lambda m: {tag: lower(replace(m.tag, '_', ' ')), mb: format('{:.1f}', m.bytes / 1e6)}),
                      status: status, error: error} ORDER BY sampled_at DESC)[:1] AS inside
    FROM live_inside_now SEMI JOIN latest USING (run_id) WHERE sampled_at > current_timestamp - INTERVAL 3 SECOND
), flame_rows AS (                              -- the frames that every stack shares are left out, and boxes too narrow to see
    SELECT backend, server, test AS sampled, 100 * starts_us / total_us AS x, 100 * width_us / total_us AS w, depth, frame, layer FROM flame_layout('live_stacks_now') WHERE width_us > total_us / 80
), flame_base AS (
    SELECT greatest(1, min(depth) FILTER (WHERE w < 97) - 1) AS base, max(depth) AS top FROM flame_rows
), flame AS (
    SELECT array_agg({x: round(x, 2), w: round(w, 2), y: 20 * (depth - base), name: replace(frame, 'duckdb::', ''), css: g.css, part: lower(g.title), wide: w > 5} ORDER BY depth, x) AS boxes,
           20 * (max(top) - max(base) + 1) AS height, max(shown_name(server)) AS flame_server, max(shown_name(backend)) AS flame_backend, max(sampled) AS flame_sampled
    FROM flame_rows CROSS JOIN flame_base JOIN layer_groups g ON list_contains(g.layers, layer) WHERE depth >= base
), flame_parts AS (
    SELECT array_agg({title: title, css: css} ORDER BY place) AS parts FROM layer_groups
), wrong AS (
    SELECT array_agg({test: test, server: server, backend: backend, problem: left(problem, 300)})[:8] AS problems FROM problems SEMI JOIN latest USING (run_id)
)
SELECT tera_render('live_now.tera', {run_id: run_id, sampled: coalesce(sampled, 'not yet'), calls_done: calls_done, running: coalesce(running, []), servers: coalesce(servers, []), charts: coalesce(charts, []), calls: coalesce(calls, []),
                                     inside: coalesce(inside, []), flame: coalesce(boxes, []), flame_height: height, flame_server: flame_server, flame_backend: flame_backend, flame_sampled: flame_sampled, parts: parts, problems: coalesce(problems, [])}::JSON, template_path := 'templates/*.tera') AS html
FROM latest CROSS JOIN servers_now CROSS JOIN charts CROSS JOIN finished CROSS JOIN running CROSS JOIN inside CROSS JOIN flame CROSS JOIN flame_parts CROSS JOIN wrong;

-- What the runner does for the live view, and how often. Rendered once, because these statements never change during a run.
CREATE OR REPLACE TABLE live_work AS
SELECT work.*, tera_render(work.template, s::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
FROM settings s CROSS JOIN UNNEST([
    {place: 1, template: 'live_outside.tera', every_s: 1},
    {place: 2, template: 'live_fold.tera', every_s: 30},             -- sooner while somebody looks at the page: live_events
    {place: 3, template: 'live_trim.tera', every_s: 30}]) AS u(work);

CREATE OR REPLACE STREAM live_sampler GET '/live/sampler' WITH (interval = '1s') AS
SELECT receipt.status, receipt.error FROM (SELECT array_agg(quackapi_selfdispatch(executable_sql) ORDER BY place) AS receipts FROM live_work WHERE epoch(current_timestamp)::BIGINT % every_s = 0) CROSS JOIN UNNEST(receipts) AS u(receipt);

-- With LIVE=inside: the readings as rows, then a question to each Quackapi that is under load.
CREATE OR REPLACE STREAM live_asker GET '/live/asker' WITH (interval = '1s') AS
WITH folded AS MATERIALIZED (
    SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS folds FROM live_work WHERE template = 'live_fold.tera'
), questions AS (
    SELECT tera_render('live_inside.tera', l::JSON, autoescape := false, template_path := 'templates/*.tera') AS executable_sql
    FROM folded CROSS JOIN server_log l SEMI JOIN (FROM live_recent QUALIFY row_number() OVER (PARTITION BY backend, server ORDER BY sampled_at DESC) = 1 AND under_load) r USING (run_id, backend, server)
    WHERE starts_with(l.server, 'quackapi') AND len(folds) = 1
)
SELECT receipt.status, receipt.error FROM (SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM questions) CROSS JOIN UNNEST(receipts) AS u(receipt);

-- With LIVE=flame: a second of stacks from the Quackapi that is under load, then the same stacks as a row. The page draws the newest one.
CREATE OR REPLACE STREAM live_flamer GET '/live/flamer' WITH (interval = '4s') AS
WITH folded AS MATERIALIZED (
    SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS folds FROM live_work WHERE template = 'live_fold.tera'
), under_load AS (
    SELECT s.*, getenv('PERF_BIN') AS perf_bin FROM folded CROSS JOIN server_starts s
    SEMI JOIN (FROM live_recent QUALIFY row_number() OVER (PARTITION BY backend, server ORDER BY sampled_at DESC) = 1 AND under_load) r USING (run_id, backend, server)
    WHERE starts_with(s.server, 'quackapi') AND len(folds) = 1
), sampled AS MATERIALIZED (
    SELECT u, array_agg(quackapi_selfdispatch(tera_render('live_perf.tera', u::JSON, autoescape := false, template_path := 'templates/*.tera'))) AS receipts FROM under_load u GROUP BY ALL
), stored AS MATERIALIZED (
    SELECT array_agg(quackapi_selfdispatch(tera_render('live_flame.tera', u::JSON, autoescape := false, template_path := 'templates/*.tera'))) AS receipts
    FROM sampled CROSS JOIN UNNEST(receipts) AS r(receipt) WHERE receipt.status = 200
)
SELECT receipt.status, receipt.error FROM stored CROSS JOIN UNNEST(receipts) AS u(receipt);

-- The page is a dispatch of its own, after the fold, so that it sees the rows the fold has just added.
CREATE OR REPLACE STREAM live_events GET '/live/events' WITH (interval = '2s') AS
WITH folded AS MATERIALIZED (
    SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS folds FROM live_work WHERE template = 'live_fold.tera'
), drawn AS MATERIALIZED (
    SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM (SELECT CASE WHEN len(folds) = 1 THEN 'SELECT html FROM live_page' END AS executable_sql FROM folded)
)
SELECT r::JSON->>'html' AS html FROM drawn CROSS JOIN UNNEST(receipts) AS u(receipt) CROSS JOIN UNNEST(receipt.rows) AS w(r);

CREATE OR REPLACE ROUTE live_page GET '/live' AS
SELECT tera_render('page.tera', {title: 'Quackapi benchmark, live', nav: '<a href="/">Results</a><a href="/live" aria-current="page">Live</a>', body: tera_render('live_page.tera', '{}'::JSON, autoescape := false, template_path := 'templates/*.tera')}::JSON,
                   autoescape := false, template_path := 'templates/*.tera') AS html;
