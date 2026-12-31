-- Puts the browser's wait for each request beside the server's time for it. Load it after your own routes.
--
-- 1. Every answer carries its request ID in a Server-Timing header, the one answer header a page's timings show.
-- 2. static/timings.js sends the browser's own timings of those requests to POST /browser-timings.
-- 3. That route looks up the server's record of each request and keeps both in one row.

CREATE TABLE IF NOT EXISTS browser_timings (
  request_id VARCHAR PRIMARY KEY, route VARCHAR, path VARCHAR, status INTEGER, received_at TIMESTAMPTZ, page VARCHAR,
  total_ms DOUBLE,      -- from the moment the page asked until the last byte arrived
  queued_ms DOUBLE,     -- before the request was sent: waiting for a free connection, or opening one
  waiting_ms DOUBLE,    -- from sending the request to the first byte of the answer
  download_ms DOUBLE,   -- from the first byte to the last
  server_ms DOUBLE,     -- quackapi's time for the request, all of it
  sql_ms DOUBLE,        -- of that, the handler's SQL
  bytes BIGINT, protocol VARCHAR
);

CREATE OR REPLACE MIDDLEWARE request_id_for_the_browser AFTER ALL AS
SELECT true AS allow, NULL::INTEGER AS status, NULL::VARCHAR AS body,
       'Server-Timing' AS header_name, concat('request;desc="', $request_id, '"') AS header_value;

-- Anyone can call this route, so it only keeps timings of requests that this server answered, and one row for each.
CREATE OR REPLACE ROUTE browser_timings_add POST '/browser-timings' STATUS 204 HIDDEN
  PARAM page VARCHAR MAX_LENGTH 500
  PARAM timings STRUCT(request_id VARCHAR, total_ms DOUBLE, queued_ms DOUBLE, waiting_ms DOUBLE, download_ms DOUBLE, bytes BIGINT, protocol VARCHAR)[]
AS
INSERT INTO browser_timings BY NAME
SELECT r.request_id, r.route_name AS route, r.path, r.status, r.received_at, $page AS page,
       t.total_ms, t.queued_ms, t.waiting_ms, t.download_ms, r.duration_ms AS server_ms,
       coalesce(r.sql_prepare_ms, 0) + coalesce(r.sql_execute_ms, 0) AS sql_ms, t.bytes, t.protocol
FROM (SELECT unnest($timings, recursive := true)) t
JOIN quackapi_requests() r USING (request_id)
ON CONFLICT DO NOTHING;

-- One row per request, with its time cut into parts that add up to what the user waited.
CREATE OR REPLACE VIEW request_waits AS
SELECT request_id, received_at, route, path, page, total_ms, bytes, protocol,
       unnest([{part: 'browser queue', ms: queued_ms},
               {part: 'network', ms: greatest(waiting_ms - server_ms, 0)},
               {part: 'sql', ms: least(sql_ms, waiting_ms)},
               {part: 'rest of the server', ms: greatest(least(server_ms, waiting_ms) - sql_ms, 0)},
               {part: 'download', ms: download_ms}], recursive := true)
FROM browser_timings;

-- The same numbers one per row, so that one query can hold them next to numbers from elsewhere.
CREATE OR REPLACE VIEW browser_metrics AS
SELECT received_at AS observed_at, 'browser' AS source, 'request_wait_seconds' AS name,
       MAP {'part': part, 'request_id': request_id, 'route': route} AS labels, ms / 1000 AS value
FROM request_waits;

CREATE OR REPLACE VIEW browser_metric_kinds AS
SELECT 'request_wait_seconds' AS name, 'seconds' AS unit, 'gauge' AS kind, 'lower' AS better,
       'One part of the time a browser waited for one request' AS about;
