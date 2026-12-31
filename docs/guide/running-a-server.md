# Running a server

```sql
FROM quackapi_serve(8000);
```

The call returns at once and the server keeps running in the background while the DuckDB shell stays
usable. It listens on `127.0.0.1` only. Routes you create, replace or drop take effect immediately.

| You want | Write |
|---|---|
| A process that stays up until it is stopped (systemd, Docker, a script) | `FROM quackapi_serve(8000, block := true);` |
| The API to follow your SQL file when you save it | `FROM quackapi_serve(8000, reload := 'app.sql');` ([guide](reload.md)) |
| To wait until the server answers | `FROM quackapi_wait(8000, 5000);` |
| To see the servers and how busy they are | `FROM quackapi_servers();` |
| To see the requests running now | `FROM quackapi_active_requests();` |
| To stop one of them | `SELECT quackapi_cancel_request('its request_id');` |
| To see speed and errors per route, last minute | `FROM quackapi_route_stats();` |
| The routes you saved before a restart | `FROM quackapi_serve(8000, restore := true);` ([guide](after-a-restart.md)) |
| To see recent requests | `FROM quackapi_requests();` |
| All of that in a browser | [the admin page](admin-page.md) |
| Metrics, traces, and why a route is slow | [Monitoring](monitoring.md) |
| To run SQL in it while `block := true` holds its shell | [Operating a running server](operating.md) |
| To stop it | `FROM quackapi_stop(8000);` |
| To stop within 8 seconds even if a request takes longer | `FROM quackapi_serve(8000, drain_timeout_sec := 8);` ([guide](hooks.md#how-long-a-stop-may-take)) |
| SQL that runs when it starts or stops | `CREATE HOOK … ON START AS …` ([guide](hooks.md)) |
| HTTPS | [a proxy in front](https.md) |
| Other machines to reach it | `host := '0.0.0.0'`, after reading [Security](../../README.md#security) |

Every option and setting, with its default, is in the
[function reference](../reference/functions.md). Every server also has `/docs`, `/redoc` and
`/openapi.json` ([guide](openapi.md)), and `/health` and `/healthz` for a supervisor to poll. A `GET` route of
your own at one of those two paths takes its place.

When a disk is full, writes answer 500 and the rest goes on. If DuckDB could not finish a write to its database file, it
refuses every query until the file is opened again. `/health` then answers 503, and a `block := true` server ends with
an error, so let something start it again, such as systemd or Docker's `--restart`. Nothing that was confirmed is lost.

## How many requests at once

| Option | Default | What it limits |
|---|---|---|
| `worker_threads` | 32 | Requests being answered at the same time |
| `max_streams` | 1,000 | Open event streams, WebSockets and [streamed answers](response-formats.md#large-answers-sent-as-they-are-made), which do not count as one of the above |
| `max_pending_requests` | 10,000 | Other open connections: requests waiting for their turn, and idle ones |

They hold for the whole server, not per route. When slow requests hold up the workers, more threads stand in for
them, up to 128 workers, so a few heavy reports do not stop everyone else or the health check. If you set
`worker_threads` yourself, that number is exact. A client that sends its request body slowly
does not take a worker's place until all of it is there. After `read_timeout_sec`, a body that has come in at less than
500 bytes a second on average is given up. Connections past the limit are closed without an answer.

`quackapi_serve` raises the process's own limit on open files as far as the system lets it. If that still leaves too
few for all these connections, it accepts fewer, so that DuckDB can always open the files it needs.

On Windows every open connection holds a worker. None of this is DuckDB's `threads` setting, which says how many
cores one query may use.

For a setting that makes every route faster on Linux, see [running the server fast](performance.md).

## Which sites and hosts may use it

| Option | What it does |
|---|---|
| `cors_origins := 'https://app.example, https://*.app.example'` | Lets pages of these sites read the answers. `*` is every site |
| `cors_methods`, `cors_headers`, `cors_expose_headers`, `cors_max_age` | The rest of the CORS answer. By default a site may use every method and send any header |
| `cors_credentials := true` | Lets those pages send cookies. Not together with `*` |
| `trusted_hosts := 'api.example, *.api.example'` | Refuses requests for any other host name with 400 |
| `https_redirect := true` | Sends visitors who came over `http://` to `https://`, as the proxy's `X-Forwarded-Proto` tells |
| `security_headers := true` | Adds `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `Referrer-Policy`, and `Strict-Transport-Security` on HTTPS |
| `hide_errors := true` | Sends `Internal Server Error`, or a general text with a 409 or 422, instead of the database's message, also when a WebSocket closes. stderr still has the message |

A route, group, stream or mount can have its own list of sites: `CORS 'https://partner.example'`, `CORS '*'` or
`CORS 'none'` on it, and `cors = '…'` in `CREATE GROUP`. The route's list wins over the group's, and that over the
server's. `/health` answers whatever the host name, because load balancers ask by IP address,
unless the route there is your own.

```sql
CREATE GROUP partner WITH (prefix = '/partner', cors = 'https://partner.example');
CREATE ROUTE partner_orders GET '/orders' GROUP partner AS SELECT 1 AS id;
CREATE ROUTE prices GET '/prices' CORS '*' AS SELECT 9.5 AS price;
```

For a server on the internet, start with
`quackapi_serve(8000, trusted_hosts := 'api.example', security_headers := true, hide_errors := true)`.

## A machine without internet access

At start `quackapi_serve` looks for `curl_httpfs`, a faster client for the calls that your SQL makes to other
services, and downloads it if it is not installed. Where the download host cannot be reached, that adds seconds to
every start. Pass `http_client := 'httplib'` there, or anywhere your routes call nobody.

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
logging is enabled. In a path, the value of a parameter with such a name, as in
`/reset/:token`, is logged as `[left out]`, and so is a value that is a token.
Avoid putting credentials in paths all the same, and only allowlist headers
needed for operations.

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
