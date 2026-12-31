-- Loaded into a tested Quackapi only when LIVE=inside: one route that says what the server is doing at this moment.
CREATE ROUTE rig_live GET '/_rig/live' AS
SELECT servers, requests, routes, memory
FROM (SELECT array_agg(s) AS servers FROM quackapi_servers() s)
CROSS JOIN (SELECT array_agg(r) FILTER (route_name IS DISTINCT FROM 'rig_live') AS requests FROM quackapi_active_requests() r)
CROSS JOIN (SELECT array_agg(r) FILTER (route_name IS DISTINCT FROM 'rig_live') AS routes FROM quackapi_route_stats() r)
CROSS JOIN (SELECT array_agg({tag: tag, bytes: memory_usage_bytes}) FILTER (memory_usage_bytes > 0) AS memory FROM duckdb_memory());
