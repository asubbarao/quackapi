-- What each change to Quackapi did to its speed. Load after log.sql, before dashboard.sql.
-- A fix is a row here and a run that had both builds in it, side by side: 'quackapi' without the change and 'quackapi candidate' with it.
-- The numbers come from the run, so a new fix needs one row and one run. `kind` is 'fix', 'setback' (a change that cost speed),
-- 'benchmark' (the measurement changed, not Quackapi) or 'total' (all changes at once); `measure` is what the change was for, 'speed' or 'memory'.
CREATE OR REPLACE VIEW fixes AS
SELECT UNNEST([
    {run_id: '2026-12-23-pr101', kind: 'fix', measure: 'speed', pull_request: 101, title: 'Large bodies are read once',
     story: 'The server looked at a request body one byte at a time and copied it four times on its way into the query. Now it reads the body once. Small requests also run in one transaction instead of two.'},
    {run_id: '2026-12-24-main', kind: 'fix', measure: 'speed', pull_request: 116, title: 'No thread for a short stream, no copy of the route',
     story: 'Every event stream started a stand-in thread and ended it again. Now one starts only when no worker is free. Each request also stopped copying the whole description of its route, and limits on parameters are checked without converting the value twice.'},
    {run_id: '2026-12-25-c6bb373', kind: 'fix', measure: 'speed', pull_request: 121, title: 'Postgres and MySQL connections stay open',
     story: 'After each request the connection was reset: one extra trip to Postgres, three to MySQL, often more work than the query itself. The next request now takes the connection as it is, unless something in the query could have changed it.'},
    {run_id: '2026-12-25-mysql', kind: 'benchmark', measure: 'speed', pull_request: 131, title: 'MySQL traffic is no longer compressed',
     story: 'The benchmark had compression on for Quackapi and off for FastAPI. Both now run without it.'},
    {run_id: '2026-12-25-sqlite', kind: 'fix', measure: 'speed', pull_request: 126, title: 'SQLite files stay open',
     story: 'Each request opened the SQLite file, read its whole list of tables and closed it, which was about half of the work. The file now stays open, and every request still sees the newest data.'},
    {run_id: '2026-12-25-memory', kind: 'fix', measure: 'memory', pull_request: 129, title: 'Memory goes back after large answers',
     story: 'A server that had sent large answers held on to that memory for as long as it ran. It now hands it back two seconds after the last large answer, at the same speed.'},
    {run_id: '2026-12-26-upload', kind: 'setback', measure: 'speed', pull_request: 134, title: 'A security check made uploads slower',
     story: 'A new check for protected rows copied every value of a request two more times, also when no table was protected. The benchmark caught it.'},
    {run_id: '2026-12-26-upload-fix', kind: 'fix', measure: 'speed', pull_request: 139, title: 'The check skips unprotected tables',
     story: 'It now looks for a protected table first, and leaves the request alone if there is none.'},
    {run_id: '2026-12-26-pg-encode', kind: 'fix', measure: 'speed', pull_request: 140, title: 'More Postgres queries keep their connection',
     story: 'A query that turned bytes into text was not on the list of harmless ones, so its connection was still reset after every request.'},
    {run_id: '2026-12-26-upload-content', kind: 'fix', measure: 'speed', pull_request: 140, title: 'Uploads are no longer copied for each field',
     story: 'DuckDB copied the whole file every time a query read something about it, even just its name. The content now travels apart from the rest.'},
    {run_id: '2026-12-26-sqlite-writes', kind: 'fix', measure: 'speed', pull_request: 142, title: 'SQLite writers wait in line',
     story: 'SQLite lets one writer in at a time, and a writer that finds the door closed sleeps for longer than the write takes. Writers of one file now queue inside Quackapi, and the next one goes in at once.'},
    {run_id: '2026-12-26-engine', kind: 'benchmark', measure: 'speed', pull_request: 143, title: 'Quackapi runs in the official DuckDB',
     story: 'The benchmark ran Quackapi in a DuckDB that we had compiled, which is slower than the released one that FastAPI had. Both now use the released one, as people will.'},
    {run_id: '2026-12-27-plan-small', kind: 'fix', measure: 'speed', pull_request: 149, title: 'Postgres keeps the plan of a query',
     story: 'Postgres read each query twice and planned it again for every request. It now does so once per connection, and later requests only send their values.'},
    {run_id: '2026-12-27-first', kind: 'total', measure: 'speed', pull_request: NULL, title: 'All of it together',
     story: 'The version from before this work beside today’s, on DuckDB data. This is more than the fixes above add up to, because the first round of speed work came before the benchmark could measure single fixes.'}
], recursive := true);

-- One row per fix and test: the build with the change against the build without it, from the pairs of each repeat, with the same
-- 95% range as `comparison`. Above 1 is better: more requests per second, a lower 99th percentile at a fixed rate, or less memory.
CREATE OR REPLACE VIEW fix_effects AS
WITH both_builds AS (
    SELECT run_id, backend, test, connections, f.measure, contains(w.load_command, '--latency-correction') AS fixed_rate,
           CASE WHEN f.measure = 'memory' THEN o.memory_mb / w.memory_mb WHEN fixed_rate THEN o.p99_ms / w.p99_ms ELSE w.rps / o.rps END AS gain,
           CASE WHEN f.measure = 'memory' THEN o.memory_mb WHEN fixed_rate THEN o.p99_ms ELSE o.rps END AS value_before,
           CASE WHEN f.measure = 'memory' THEN w.memory_mb WHEN fixed_rate THEN w.p99_ms ELSE w.rps END AS value_after
    FROM fixes f JOIN measurements w USING (run_id) JOIN measurements o USING (run_id, backend, test, connections, repeat_no)
    WHERE w.server = 'quackapi candidate' AND o.server = 'quackapi' AND w.all_correct AND o.all_correct AND w.rps IS NOT NULL
), summed AS (
    SELECT run_id, backend, test, connections, fixed_rate, CASE WHEN measure = 'memory' THEN 'MB' WHEN fixed_rate THEN 'ms, 99th percentile' ELSE 'requests per second' END AS unit,
           count(gain) AS repeats, median(gain) AS gain, median(value_before) AS value_before, median(value_after) AS value_after,
           array_agg(gain ORDER BY gain) AS gains, greatest(1, floor(count(gain) / 2 - 0.98 * sqrt(count(gain))))::INTEGER AS low_rank
    FROM both_builds GROUP BY ALL HAVING count(gain) >= 6
)
SELECT s.* EXCLUDE (gains, low_rank), gains[low_rank] AS gain_low, gains[-low_rank] AS gain_high,
       CASE WHEN gain_low > 1 THEN 'better' WHEN gain_high < 1 THEN 'worse' ELSE 'no clear change' END AS verdict,
       o.times_fastapi AS ratio_before, w.times_fastapi AS ratio_after
FROM summed s
LEFT JOIN comparison o ON o.run_id = s.run_id AND o.backend = s.backend AND o.test = s.test AND o.connections = s.connections AND o.server = 'quackapi'
LEFT JOIN comparison w ON w.run_id = s.run_id AND w.backend = s.backend AND w.test = s.test AND w.connections = s.connections AND w.server = 'quackapi candidate';
