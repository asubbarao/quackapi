# Running a server

```sql
FROM quackapi_serve(8000);
```

The call returns at once and the server keeps running in the background while the DuckDB shell stays
usable. It listens on `127.0.0.1` only. Routes you create, replace or drop take effect immediately.

| You want | Write |
|---|---|
| A process that stays up until it is stopped (systemd, Docker, a script) | `FROM quackapi_serve(8000, block := true);` |
| To wait until the server answers | `FROM quackapi_wait(8000, 5000);` |
| To see the servers and how busy they are | `FROM quackapi_servers();` |
| To see the requests running now | `FROM quackapi_active_requests();` |
| To stop one of them | `SELECT quackapi_cancel_request('its request_id');` |
| To see speed and errors per route, last minute | `FROM quackapi_route_stats();` |
| To see recent requests | `FROM quackapi_requests();` |
| All of that in a browser | [the admin page](admin-page.md) |
| To stop it | `FROM quackapi_stop(8000);` |
| HTTPS | [a proxy in front](https.md) |
| Other machines to reach it | `host := '0.0.0.0'`, after reading [Security](../../README.md#security) |

Every option and setting, with its default, is in the
[function reference](../reference/functions.md). Every server also has `/docs`, `/redoc` and
`/openapi.json` ([guide](openapi.md)), and `/health` and `/healthz` for a supervisor to poll.

## How many requests at once

HTTP concurrency is server-wide: by default up to 32 requests are active at
once (`worker_threads`). On Linux and macOS a worker is taken per request, so an
open connection that is not sending anything costs no worker; on Windows each open
connection holds one. Up to `worker_threads + max_pending_requests` connections
(32 + 10,000) can be open, or 64 fewer than the process may open files
(`ulimit -n`) if that is lower. These are configurable server-wide limits,
not per-route limits; all routes share the same pool. Connections past the limit
are closed without a guaranteed HTTP error response. This is separate
from DuckDB's `threads` setting, which controls query execution.

For a setting that makes every route faster on Linux, see [running the server fast](performance.md).

## Logs

`access_log` defaults to structured stderr JSON; `false` disables it and a table
name enables asynchronous table-backed logging. Table writes batch up to 100
rows or one second; `quackapi_telemetry_flush` drains pending rows without
stopping the server. The queue uses 10,000 entries and reports overflow in
`/healthz` as `access_log_overflow_count`. See [the log table's columns](headers-cookies-redirects.md#table-backed-access-logs).

Access-log headers are opt-in through the `log_headers` allowlist (empty by
default). Sensitive names such as `Authorization`, `Cookie`, `Set-Cookie`,
`X-API-Key`, and names containing `token`, `secret`, or `password` remain
redacted even if allowlisted. Sensitive query keys are redacted when query
logging is enabled. Avoid putting credentials in request bodies or paths, and
only allowlist headers needed for operations.

To log the SQL that DuckDB runs as well, see [SQL execution logging](../../QUERY_LOGGING.md).

## Settings that affect the whole database

`memory_limit` and `preserve_insertion_order` apply
to every connection in the database, not only to HTTP handlers, so
`quackapi_serve` changes them only when asked:

1. `memory_limit := '…'` named parameter on `quackapi_serve` wins  
2. else `SET quackapi_memory_limit = '…'`  
3. else DuckDB's `memory_limit` is left as it is
4. `preserve_insertion_order := true|false` sets it; omitted, it is left as it is

```sql
-- App that needs headroom (PDF/HTML workloads, large joins, etc.)
SELECT * FROM quackapi_serve(8000, memory_limit := '4GB');

-- Or configure once for the session, then serve:
SET quackapi_memory_limit = '4GB';
SELECT * FROM quackapi_serve(8000);

-- Or set DuckDB's limit yourself — serve will not overwrite it:
SET memory_limit = '4GB';
SELECT * FROM quackapi_serve(8000);
```

## Limits

Request bodies are limited to 8 MiB unless you raise both the route's and the server's limit
([request bodies](request-bodies.md#body-size-limit)). Query time and response size are limited too
([request budgets](../RESOURCE_LIMITS.md)).
