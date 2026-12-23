-- Turns `steps` into the comparison. A cell counts only if every request got the expected status and no request failed.

CREATE OR REPLACE VIEW contract AS
WITH answers AS (
    SELECT track, stack, workload AS case_name, rows[1].content::VARCHAR AS response,
           string_split(response, chr(10)) AS lines, lines[-1] AS http_status,
           array_to_string(lines[:-2], chr(10)) AS answer
    FROM steps WHERE kind = 'contract'
), comparable AS (                  -- error wording differs by design: compare which fields were rejected, not the prose
    SELECT * EXCLUDE (response, lines),
           CASE WHEN http_status = '422'
                THEN list_sort(list_transform(from_json(answer, '{"detail":[{"loc":["VARCHAR"]}]}').detail, lambda d: array_to_string(d.loc, '.')))::VARCHAR
                WHEN case_name = 'plaintext' THEN answer
                ELSE json(answer)::VARCHAR END AS comparable
    FROM answers
)
SELECT track, case_name, array_agg(DISTINCT http_status) AS statuses, array_agg(DISTINCT comparable) AS answers,
       len(statuses) = 1 AND len(answers) = 1 AS same, array_agg({stack: stack, answer: answer[:300]}) AS samples
FROM comparable GROUP BY ALL ORDER BY same, track, case_name;

CREATE OR REPLACE VIEW cells AS
WITH process_stats AS (
    SELECT block_no, cell_no, kind,
           list_transform(list_filter(string_split(rows[1].content::VARCHAR, chr(10)), lambda l: l != ''), lambda l: string_split(string_split(l, ') ')[-1], ' ')) AS fields
    FROM steps WHERE kind IN ('cpu before', 'cpu after')
), usage AS (                       -- /proc/<pid>/stat: utime + stime in 10 ms ticks, resident memory in 4 KB pages
    SELECT block_no, cell_no, kind,
           list_sum(list_transform(fields, lambda f: f[12]::BIGINT + f[13]::BIGINT)) / 100.0 AS cpu_seconds,
           list_sum(list_transform(fields, lambda f: f[22]::BIGINT)) * 4096 / 1e6 AS memory_mb
    FROM process_stats
), loads AS (
    SELECT * EXCLUDE (rows, body), rows[1].summary::STRUCT(total DOUBLE, "requestsPerSec" DOUBLE, slowest DOUBLE, "sizePerRequest" BIGINT) AS summary,
           rows[1].latencyPercentiles::MAP(VARCHAR, DOUBLE) AS latency,
           rows[1].statusCodeDistribution::MAP(VARCHAR, BIGINT) AS codes,
           rows[1].errorDistribution::MAP(VARCHAR, BIGINT) AS errors
    FROM steps WHERE kind = 'load'
)
SELECT l.track, l.stack, l.workload, l.connections, l.rate, l.repeat_no, l.block_no,
       codes[expected] AS requests,
       codes[expected] / summary.total AS rps,         -- not oha's requestsPerSec, which also counts failed connections
       latency['p50'] * 1000 AS p50_ms, latency['p99'] * 1000 AS p99_ms, summary.slowest * 1000 AS max_ms,
       (a.cpu_seconds - b.cpu_seconds) * 1e6 / requests AS cpu_us_per_request,
       (a.cpu_seconds - b.cpu_seconds) / summary.total AS cores_used,
       a.memory_mb, codes, errors,
       l.status = 200 AND map_keys(codes) = [expected] AND cardinality(errors) = 0 AS valid
FROM loads l
JOIN usage a ON a.block_no = l.block_no AND a.cell_no = l.cell_no AND a.kind = 'cpu after'
JOIN usage b ON b.block_no = l.block_no AND b.cell_no = l.cell_no AND b.kind = 'cpu before';

CREATE OR REPLACE VIEW summary AS   -- medians over repeats, with the spread
SELECT track, workload, connections, stack, len(array_agg(repeat_no)) AS repeats, bool_and(valid) AS valid,
       round(median(rps)) AS rps, round(min(rps)) AS rps_min, round(max(rps)) AS rps_max,
       round(median(p50_ms), 2) AS p50_ms, round(median(p99_ms), 2) AS p99_ms, round(max(max_ms), 1) AS max_ms,
       round(median(cpu_us_per_request)) AS cpu_us, round(median(cores_used), 2) AS cores, round(median(memory_mb)) AS memory_mb
FROM cells GROUP BY ALL ORDER BY track, workload, connections, stack;
