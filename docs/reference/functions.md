# Function reference — every `quackapi_*`

Every function and setting quackapi adds to DuckDB. Run `LOAD quackapi;` first.

---

## Server lifecycle

### `quackapi_serve([port], host := …, static_dir := …, cors_origins := …, memory_limit := …, log_level := …, slow_request_ms := …, log_headers := …, log_query := …, request_ring := …, access_log := …, enable_logging := …, health_routes := …, threads := …, preserve_insertion_order := …, enable_http_metadata_cache := …, worker_threads := …, keep_alive_max_count := …, keep_alive_timeout_sec := …, read_timeout_sec := …, write_timeout_sec := …, compression := …, compression_min_bytes := …, http_client := …, block := …, restore := …, reload := …, reuse_port := …, trusted_proxies := …, admin_auth := …, admin_claim := …, query_timeout_ms := …, max_response_bytes := …, max_request_bytes := …, cancel_on_disconnect := …, max_pending_requests := …, max_streams := …, handler_cache := …, job_workers := …, max_queued_jobs := …, docs := …, api_title := …, api_version := …, api_description := …, openapi := …, docs_url := …, redoc_url := …, openapi_url := …, docs_assets := …, swagger_ui_parameters := …, cors_credentials := …, cors_methods := …, cors_headers := …, cors_expose_headers := …, cors_max_age := …, trusted_hosts := …, https_redirect := …, security_headers := …, hide_errors := …, strict_content_type := …, drain_timeout_sec := …, error_format := …, otlp_endpoint := …, otlp_headers := …, trace_sample := …, service_name := …, service_version := …, server_timing := …)`

The former `pg_dsn` / `quackapi_pg_dsn` native adapter is removed. Nonempty
legacy settings fail explicitly; use DuckDB's `postgres` extension and an
attached catalog instead.


| | |
|--|--|
| **Kind** | Table function |
| **Args** | `port INTEGER` optional (default in implementation if omitted — prefer passing explicitly, e.g. `8000`) |
| **Named** | `host VARCHAR` (default `127.0.0.1`), `static_dir VARCHAR` (default empty), `cors_origins VARCHAR` (default empty), `memory_limit VARCHAR` (default empty), `log_level VARCHAR` (default `info`), `slow_request_ms BIGINT` (default `1000`; at `warn`, requests this slow are logged), `log_headers VARCHAR` (default empty; comma-separated header allowlist), `log_query BOOLEAN` (default `false`; redacted raw query), `access_log ANY` (default `true`: stderr JSON; `false`: off; table name: table-backed), `enable_logging BOOLEAN` (default `false`), `health_routes BOOLEAN` (default `true`), `threads VARCHAR` (default empty), `preserve_insertion_order BOOLEAN` (omitted: left as it is), `enable_http_metadata_cache BOOLEAN` (default `true`), `worker_threads INTEGER` (default `32`, and up to 128 while slow requests hold those up; a number you set is exact), `keep_alive_max_count INTEGER` (default `10000`), `keep_alive_timeout_sec INTEGER` (default `10`), `read_timeout_sec INTEGER` (default `30`), `write_timeout_sec INTEGER` (default `30`), `compression ANY` (default `auto`; `true`/`false` map to `auto`/`off`), `compression_min_bytes BIGINT` (default `1024`), `http_client VARCHAR` (default `auto`; `auto`\|`curl`\|`httplib`), `block BOOLEAN` (default `false`), `restore BOOLEAN` (default `false`), `reload ANY` (a path, a pattern or a list of them; omitted: no file is watched), `reuse_port BOOLEAN` (default `false`), `trusted_proxies VARCHAR` (default empty), `admin_auth VARCHAR` and `admin_claim VARCHAR` (default: no admin page), `query_timeout_ms BIGINT` (default `30000`), `max_response_bytes BIGINT` (default `16777216`), `max_request_bytes BIGINT` (default `8388608`, maximum `1073741824`; server hard ceiling), `cancel_on_disconnect BOOLEAN` (default `false`), `max_pending_requests BIGINT` (default `10000`), `max_streams BIGINT` (default `1000`; open event streams, WebSockets and streamed answers), `job_workers INTEGER` (default `2`, `0` to `64`; threads that run [`ASYNC` handlers](../guide/background-jobs.md); `0` also stops sending webhooks), `max_queued_jobs BIGINT` (default `10000`; jobs that may wait in the queue of an `ASYNC` route before it answers 503), `docs BOOLEAN` (default `true`; `false` turns off `/docs`, `/redoc` and `/openapi.json`), `api_title VARCHAR`, `api_version VARCHAR`, `api_description VARCHAR` (what the API description says about itself), `openapi VARCHAR` (JSON merged into it), `docs_url`, `redoc_url`, `openapi_url VARCHAR` (`''` turns one off), `docs_assets VARCHAR` (default unpkg.com), `swagger_ui_parameters VARCHAR`, `cors_credentials BOOLEAN` (default `false`), `cors_methods`, `cors_headers`, `cors_expose_headers VARCHAR`, `cors_max_age`, `trusted_hosts VARCHAR` (default empty: any), `https_redirect`, `security_headers`, `hide_errors BOOLEAN` (default `false`; see [which sites and hosts may use it](../guide/running-a-server.md#which-sites-and-hosts-may-use-it)), `strict_content_type BOOLEAN` (default `true`; a JSON body needs its `Content-Type`), `drain_timeout_sec INTEGER` (omitted: a stop waits for running requests as long as they take; `0` cancels them at once), `error_format VARCHAR` (default `detail`, FastAPI's shape; `problem` for [problem+json](../guide/headers-cookies-redirects.md#errors-as-problemjson)), `handler_cache BOOLEAN` (default `true`; a repeat request plans its handler once instead of twice, or not at all when it is one `SELECT` of plain expressions with no `FROM`, and catalog changes are noticed) |
| **Returns** | `listen_url VARCHAR` |

```sql
SELECT * FROM quackapi_serve(8000);
-- http://127.0.0.1:8000

SELECT * FROM quackapi_serve(
  8000,
  host := '127.0.0.1',
  static_dir := './static',
  cors_origins := '*',
  memory_limit := '4GB',
  http_client := 'auto'   -- prefer curl_httpfs; fall back to httplib
);

-- Supervised process (launchd / KeepAlive): hold until quackapi_stop or SIGINT/SIGTERM.
-- The shell prints listen_url only when the server stops, so print the address yourself if people need it.
SELECT * FROM quackapi_serve(8000, block := true);
```

**`block`:** default `false` — serve returns immediately after bind (backward compatible).
With `block := true`, the query emits `listen_url` then waits until `quackapi_stop`
(or SIGINT/SIGTERM / query interrupt). It returns once the requests that were running have finished; SIGTERM
stops every server of the process. Prefer this over shell `sleep` / `lsof` keepalive loops. It waits after its own
transaction has ended. Between `BEGIN` and `COMMIT` that transaction stays open while it serves, and DuckDB can then not
clean up after updates or move its log into the database file, so don't put it there.

**`restore`:** default `false` — `true` first brings back the definitions that `quackapi_save()` keeps in the
database file. See [Keep your API after a restart](../guide/after-a-restart.md).

**`reload`:** loads these SQL files as `quackapi_load` does, watches them, and loads them again when they change. Not
together with `restore`. See [Reload when the file changes](../guide/reload.md).

**`reuse_port`:** default `false` — serving a port that is already in use is an error, also when the other
server is a `quackapi_serve` in another process. With `reuse_port := true` on every one of them, several processes
serve the same port and the kernel spreads connections over them (`SO_REUSEPORT`; not available on Windows).

**`trusted_proxies`:** default empty. A comma-separated list of the IP addresses of your own proxies. On connections from
them, the client address comes from `X-Forwarded-For`; it is what `RATE LIMIT ... BY ip`, `$client_ip` in middleware and
the access log use. See [HTTPS](../guide/https.md#what-trusted_proxies-accepts).

**`server_timing`:** default `false`. With `true`, every answer has a `Server-Timing` header with the request ID, the
server's time and the time of the handler's SQL. [What it tells a stranger](../guide/monitoring.md#timings-in-the-browser).

**`otlp_endpoint`, `otlp_headers`, `trace_sample`, `service_name`, `service_version`:** where traces go and how this
server is called there. See [OpenTelemetry traces](../guide/monitoring.md#opentelemetry-traces).

**`admin_auth`, `admin_claim`:** without `admin_auth` there is no admin page. With the name of a `CREATE AUTH` scheme,
`/quackapi/admin` lets in its keys or tokens that have the claim `admin_claim := 'name=value'`, such as `'scope=admin'`.
Each option needs the other. See [the admin page](../guide/admin-page.md).

**Memory limit precedence:** named param → `SET quackapi_memory_limit` → else DuckDB's `memory_limit` is left as it is. `preserve_insertion_order` is set only when the named parameter is given.

**Outbound HTTP client:** default `auto` INSTALL/LOADs community `curl_httpfs` and sets
`httpfs_client_implementation='curl'` (connection pool, HTTP/2, async). If unavailable
(Windows/WASM/offline), logs `quackapi.http_client=httplib reason=curl_httpfs_unavailable`
and continues. A start without internet access waits at most a few seconds for that. Override with
`http_client := 'httplib'` or `SET quackapi_http_client`: quackapi then installs nothing and leaves the choice of client
to DuckDB.
Inbound server remains httplib. See [curl_httpfs.md](../curl_httpfs.md).

**Start log:** one line with the address on stderr. `log_level := 'debug'` also lists every setting that the server
applied and why, and `'warn'` prints nothing.

**Access log:** a table destination is written asynchronously in batches of up to
100 rows or one second. `quackapi_telemetry_flush` drains pending rows without
stopping the server. The queue holds 10,000 entries; overflow is written to
stderr and counted as `access_log_overflow_count` in `/healthz`. A failed table
flush falls back to stderr, retries with 1-second-to-60-second backoff, emits one
warning per failure episode, and logs a recovery line when the table works again.

`request_ring BIGINT` defaults to `10000` (maximum `1000000`); `0` disables the in-memory ring.

### `quackapi_requests([port], after := …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `port INTEGER` optional; required when multiple servers are running. `after BIGINT`: only requests with a later `seq` |
| **Returns** | `request_id`, `received_at`, `method`, `path`, `route_name`, `route_path`, `status`, `duration_ms`, `sql_prepare_ms`, `sql_execute_ms`, `rows_out`, `bytes_in`, `bytes_out`, `client_ip`, `user_agent`, `http_version`, `error_type`, `error_message`, `trace_id`, `span_id`, `parent_span_id`, `sampled`, `headers`, `query`, `seq`, `execution_path`, `route_ms`, `auth_ms`, `setup_ms`, `params_ms`, `bind_ms`, `encode_ms`, `finish_ms` |

`sql_prepare_ms` is close to zero once `handler_cache` knows a handler; planning
then counts towards `sql_execute_ms`. The `_ms` columns are explained in
[Monitoring](../guide/monitoring.md#where-the-time-goes).

Returns recent TCP requests oldest-first from a bounded in-memory ring. It
returns no rows when no server is running; unknown optional fields are NULL.
The ring is independent of `access_log`, so it records requests even when
access-log output is disabled or filtered.

```sql
FROM quackapi_requests() WHERE status >= 500;
FROM quackapi_requests(8000) ORDER BY received_at;
```

### `quackapi_spans([port], after := …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | As for `quackapi_requests` |
| **Returns** | `trace_id`, `span_id`, `parent_span_id`, `name`, `kind`, `start_time`, `duration_ms`, `failed`, `attributes`, `seq` |

The same requests as OpenTelemetry spans: one per request (`kind` is `server`) and one per stage (`internal`).

### `quackapi_metrics()` and `quackapi_metrics_text()`

| | |
|--|--|
| **Kind** | Table function, and a scalar function that returns `VARCHAR` |
| **Returns** | `name`, `type`, `help`, `labels MAP(VARCHAR, VARCHAR)`, `value DOUBLE` |

Counters of every running server, as rows and in Prometheus's text format. See
[Prometheus](../guide/monitoring.md#prometheus).

### `quackapi_telemetry_status([port])`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `port INTEGER` optional; required when multiple servers are running |
| **Returns** | `sink`, `target`, `queued`, `exported_total`, `dropped_total`, `last_error`, `last_export_age_ms` |

Returns one row per configured telemetry sink. It returns no rows when no server
is running. `target` is the table name for the table sink, the address for the `otlp`
sink, and empty for stderr. `dropped_total` counts table-queue overflow, and traces that
the collector did not take.

### `quackapi_telemetry_flush([port])`

Drains pending telemetry rows for the selected running server without stopping
it. This is a synchronous completion barrier for asynchronous table sinks; a
port is required when multiple servers are running.

**Compression:** `auto` negotiates `Accept-Encoding` q-values, preferring zstd on
ties. `gzip` and `zstd` restrict the selected coding, `off` disables compression,
and bodies smaller than `compression_min_bytes` are skipped. Eligible responses
advertise `Vary: Accept-Encoding`.

---

### `quackapi_wait(port [, timeout_ms], host := …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `port INTEGER` required; `timeout_ms BIGINT` optional (omit / negative = wait until ready or interrupt) |
| **Named** | `host VARCHAR` (default `127.0.0.1`), `timeout_ms BIGINT` |
| **Returns** | `ready BOOLEAN`, `listen_url VARCHAR` (NULL when not ready) |

TCP readiness probe — returns once `host:port` accepts connections (any HTTP status,
including 404). Replaces `sleep` / `lsof` / `curl` boot loops.

```sql
SELECT * FROM quackapi_serve(8000);
SELECT ready, listen_url FROM quackapi_wait(8000, 5000);
-- true | http://127.0.0.1:8000

-- Timed miss (dead port)
SELECT ready, listen_url FROM quackapi_wait(59999, 100);
-- false | NULL
```

---

### `quackapi_stop([port])`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `port INTEGER` optional — omit to stop **all** servers |
| **Returns** | `status VARCHAR` |

```sql
SELECT * FROM quackapi_stop(8000);
-- Stopped quackapi server on port 8000

SELECT * FROM quackapi_stop();
-- Stopped all quackapi servers
```

---

### `quackapi_servers()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `host`, `port`, `listen_url`, `http_client` (`curl` or `httplib`), `http_client_reason`, `worker_threads`, `busy_workers`, `open_connections`, `waiting_requests`, `rejected_connections`, `streaming_sessions` |

One row per server, with its load at this moment:

| Column | Meaning |
|--|--|
| `busy_workers` | Workers serving a request now. More than `worker_threads` when others stand in for slow requests. Streams are not counted, except on Windows, where they hold a worker |
| `waiting_requests` | Connections with a request that no worker has started reading. Above 0 for long means that the server needs more workers or faster handlers |
| `open_connections` | Connections open now, idle ones included |
| `rejected_connections` | Connections closed since the server started because `worker_threads + max_pending_requests` were open |
| `streaming_sessions` | SSE streams, WebSockets and streamed answers open now, of `max_streams` |

`open_connections`, `waiting_requests` and `rejected_connections` are NULL on Windows, where a connection holds its worker.

```sql
SELECT port, busy_workers, worker_threads, waiting_requests FROM quackapi_servers();
```

---

### `quackapi_active_requests()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `port`, `request_id`, `method`, `path`, `route_name`, `route_path`, `client_ip`, `stage`, `age_ms`, `stage_ms`, `sql`, `cancelled` |

One row per request that a server is working on now. `stage` is `reading` (the request is arriving), `handling`
(routing, authentication and checks), `query` (the handler's SQL), `writing` (the answer is leaving) or `streaming` (an
SSE stream or WebSocket). `age_ms` counts from the start of the request and `stage_ms` from the start of its stage. `sql`
is the handler as `quackapi_routes()` shows it, without parameter values, and `path` has no query string.

```sql
FROM quackapi_active_requests() WHERE age_ms > 1000 ORDER BY age_ms DESC;
```

### `quackapi_cancel_request(request_id)`

| | |
|--|--|
| **Kind** | Scalar function |
| **Returns** | `BOOLEAN`: `true` if a request with this ID was running its query or streaming, `false` if not |

With the ID of a [background job](../guide/background-jobs.md), `job_…`, it cancels that job, also while it waits. `false`
means that the job has ended or never was.

Interrupts the request's SQL. The client gets `503 {"detail":"Request cancelled"}`; a stream or WebSocket ends
once the query it is running, if any, has finished. A request
that sent its own `X-Request-ID` keeps it, so two requests can share an ID, and both are cancelled.

```sql
SELECT quackapi_cancel_request(request_id) FROM quackapi_active_requests() WHERE route_name = 'report' AND age_ms > 10000;
```

### `quackapi_route_stats()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `port`, `route_name`, `route_path`, `window_sec`, `requests`, `requests_per_sec`, `client_errors`, `server_errors`, `error_rate`, `p50_ms`, `p90_ms`, `p99_ms`, `max_ms`, `requests_total`, `client_errors_total`, `server_errors_total` |

One row per route that has been called since its server started; requests that matched no route have a NULL name. The
`_total` columns count from the start, the others cover the last minute (`window_sec` is at most 65, and shorter just after
the start). `client_errors` are 4xx and `server_errors` 5xx; `error_rate` is the share of 5xx. Percentiles are within about
5%, and NULL for a route without a request in the window. They are counters, so a busy server cannot push requests out of
them as it does with `quackapi_requests()`, and they do not depend on the access log.

```sql
FROM quackapi_route_stats() ORDER BY p99_ms DESC;
```

**Asking a full server.** These functions run in the server's own process. When every worker is busy, a route that calls
them has to wait too, but SQL in the shell that started the server answers at once. They show other clients' paths, IP
addresses and SQL, and can stop their requests: put `REQUIRE <scheme>` on any route that calls them.

---

## Registry inspection

### `quackapi_routes()`

| | |
|--|--|
| **Returns** | `name`, `method`, `pattern`, `status`, `handler`, `require_auth`, `group_name`, `tags`, `format`, `envelope`, `empty_status`, `timeout_sec`, `schedule`, `max_request_bytes`, `mcp_tool`, `require_scope`, `execution_path`, `execution_path_reason`, `auth_optional` |

`execution_path` and the column after it say
[how the handler runs, and why not faster](../guide/monitoring.md#why-a-route-is-fast-or-slow). Reading them plans every
handler.

```sql
SELECT name, method, pattern FROM quackapi_routes();
```

---

### `quackapi_auths()`

| | |
|--|--|
| **Returns** | `name`, `kind`, `header`, `cookie`, `issuer`, `audience`, `jwks`, `keys_loaded`, `keys_error`, `tenant_claim`, `query_param`, `token_url`, `users` (the query of a `BASIC` scheme) — **never** secrets or key hashes |

`keys_loaded` and `keys_error` describe the last fetch from a `JWKS` address; 0 and NULL mean no token has needed it yet.

```sql
SELECT name, kind, header FROM quackapi_auths();
-- site | API_KEY | X-API-Key
```

---

### `quackapi_groups()`

| | |
|--|--|
| **Returns** | `name`, `prefix`, `require_auth`, `tags`, `members`, `require_scope`, `cors` |

```sql
SELECT name, prefix, members FROM quackapi_groups();
```

---

### `quackapi_queues()`

| | |
|--|--|
| **Returns** | `name`, `depth`, `in_flight`, `dead`, `max_attempts`, `visibility_timeout_sec`, `backoff_base_sec`, `run`, `at_once`, `lane` |

```sql
SELECT name, depth, in_flight, dead FROM quackapi_queues();
```

---

### `quackapi_streams()`

| | |
|--|--|
| **Returns** | `name`, `method`, `pattern`, `transport`, `interval_ms`, `handler`, `require_auth`, `group_name`, `require_scope`, `cors`, `auth_optional` |

```sql
SELECT name, pattern, transport, interval_ms FROM quackapi_streams();
```

---

### `quackapi_error_handlers()`

| | |
|--|--|
| **Returns** | `status` (`404`, `4XX`, `ANY`), `handler` |

---

### `quackapi_mounts()`

| | |
|--|--|
| **Returns** | `name`, `path`, `target`, `require_auth`, `auth_optional`, `cors`, `require_scope`, `headers` (the names only), `forward_credential`, `health` |

---

### `quackapi_mount_targets()`

| | |
|--|--|
| **Returns** | One row for each server behind a [mount](../guide/from-fastapi.md#several-servers-behind-one-mount): `mount`, `target`, `up` (`false` while requests go to the others), `open_requests`, `requests`, `failures`, `last_error`, `last_error_at` |

The numbers are of this process, since the mount was created.

```sql
SELECT mount, target, up, open_requests, last_error FROM quackapi_mount_targets();
```

---

### `quackapi_policies()`

| | |
|--|--|
| **Returns** | `name`, `kind`, `signature`, `expression`, `bound_table`, `bound_columns` |

```sql
SELECT name, kind, bound_table FROM quackapi_policies();
```

---

### `quackapi_statics()`

| | |
|--|--|
| **Returns** | `name`, `prefix`, `directory`, `require_auth`, `group_name`, `fallback`, `download`, `max_age_sec`, `require_scope` |

---

### `quackapi_hooks()`

| | |
|--|--|
| **Returns** | `name`, `event`, `sql` |

---

### `quackapi_cache()`

One row per answer that [`CACHE`](../guide/cache.md) keeps now.

| | |
|--|--|
| **Returns** | `route`, `status`, `bytes`, `hits`, `created_at`, `expires_in_ms` (`NULL` without a TTL), `etag` |

---

### `quackapi_clear_cache([route])`

| | |
|--|--|
| **Args** | `route VARCHAR` optional; omit it to drop every kept answer |
| **Returns** | `cleared UBIGINT` |

---

## Keeping definitions in the database file

Guide: [Keep your API after a restart](../guide/after-a-restart.md).

### `quackapi_save(include_secrets := …, replace := …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `include_secrets BOOLEAN` (default: the file's earlier choice, else `false`) also writes JWT secrets, as plain text; `replace BOOLEAN` (default `false`) overwrites saved definitions that this session has not restored |
| **Returns** | `status VARCHAR` |

Writes every definition to the database file. Later `CREATE`, `DROP` and changes to API keys update it.

### `quackapi_restore()`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `api_keys VARCHAR[]` (default: everything is restored) restores only the API keys of these auth schemes, with the schemes and the usage. [When to use it](../guide/after-a-restart.md#when-your-api-is-in-a-script) |
| **Returns** | `kind VARCHAR`, `name VARCHAR`, `problem VARCHAR` (NULL when nothing is wrong) |

Registers all saved definitions, or none and an error. Must run before the session creates any of its own.

### `quackapi_saved()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `kind VARCHAR`, `name VARCHAR`, `definition VARCHAR` (JSON, without secrets and key hashes) |

Lists what the file holds without registering or running any of it.

### `quackapi_forget()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `status VARCHAR` |

Removes the saved definitions from the file. Those in use stay until the database closes.

---

## Loading the API from its file

Guide: [Reload when the file changes](../guide/reload.md).

### `quackapi_load(files)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `files VARCHAR` or `VARCHAR[]`: a path, a pattern such as `'api/*.sql'`, or a list of them |
| **Returns** | `action VARCHAR` (`created`, `replaced`, `dropped`, `skipped` or `broken`), `kind VARCHAR`, `name VARCHAR`, `file VARCHAR`, `line BIGINT`, `detail VARCHAR` |

Makes the definitions, macros and views what the files say, all at once or not at all. What the files made before and no
longer have is dropped. Missing tables are created, and statements that change data do not run. One row per change.

### `quackapi_reloads()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `file VARCHAR`, `watched BOOLEAN`, `loaded_at TIMESTAMP WITH TIME ZONE`, `loads BIGINT`, `error VARCHAR`, `error_line BIGINT`, `error_at TIMESTAMP WITH TIME ZONE` |

The files that were loaded. `error` is why the last try failed, and NULL when it worked.

---

## Catching breaking changes

Guide: [Catch breaking changes before you ship them](../guide/catch-breaking-changes.md).

### `quackapi_check()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `name VARCHAR`, `kind VARCHAR` (`route`, `stream`, `middleware`, `error handler`, `auth` or `graphql`), `method VARCHAR`, `path VARCHAR`, `status VARCHAR` (`ok`, `changed`, `broken` or `unknown`), `detail VARCHAR`, `answer STRUCT("name" VARCHAR, "type" VARCHAR)[]` |

Plans the SQL behind every route in the caller's transaction, without running it. In a transaction that changed the
schema, it shows which routes that change breaks.

### `quackapi_route_dependencies()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `name VARCHAR`, `kind VARCHAR`, `method VARCHAR`, `path VARCHAR`, `object_type VARCHAR` (`table`, `view`, `macro` or `function`), `database_name VARCHAR`, `schema_name VARCHAR`, `object_name VARCHAR`, `column_name VARCHAR` (NULL: the whole object), `access VARCHAR` (`read` or `write`) |

What every route uses. Routes that `quackapi_check()` calls `broken` or `unknown` have no rows.

### `quackapi_record(routes := …, secrets := …, max_bytes := …, max_body_bytes := …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `routes VARCHAR[]` (default: every route), `secrets VARCHAR[]` more names to leave out, `max_bytes BIGINT` (default `67108864`) for the whole recording, `max_body_bytes BIGINT` (default `65536`) for one body |
| **Returns** | the columns of `quackapi_record_status()` |

Starts a new recording in memory and forgets the one before. Passwords, tokens, cookies and other secrets are
[left out](../guide/catch-breaking-changes.md#what-is-left-out). Personal data is not.

### `quackapi_record_stop()` and `quackapi_record_status()`

| | |
|--|--|
| **Kind** | Table functions |
| **Returns** | `recording BOOLEAN`, `routes VARCHAR[]`, `requests BIGINT`, `bytes BIGINT`, `max_bytes BIGINT`, `max_body_bytes BIGINT`, `dropped BIGINT` (removed to stay within `max_bytes`), `skipped BIGINT` (not recorded) |

### `quackapi_recorded()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `id BIGINT`, `recorded_at TIMESTAMPTZ`, `request_id`, `route`, `method`, `path`, `query` (all `VARCHAR`), `headers MAP(VARCHAR, VARCHAR)`, `body VARCHAR`, `signed_in BOOLEAN`, `claims MAP(VARCHAR, VARCHAR)`, `status INTEGER`, `answer_type VARCHAR`, `answer VARCHAR` (NULL when too large or not text), `answer_sha256 VARCHAR`, `answer_bytes BIGINT`, `location VARCHAR`, `duration_ms DOUBLE`, `left_out VARCHAR[]` |

The recorded requests. `CREATE TABLE traffic AS FROM quackapi_recorded()` keeps them.

### `quackapi_replay([source], writes := …, ignore := …, trust_functions := …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `source VARCHAR` a table, view or file with the columns of `quackapi_recorded()` (default: the recording in memory), `writes BOOLEAN` (default `false`) also runs writes, on a copy of the default database in memory, `ignore VARCHAR[]` fields of the answer that may differ, `trust_functions VARCHAR[]` functions of other extensions that only read |
| **Returns** | `id BIGINT`, `route VARCHAR`, `method VARCHAR`, `path VARCHAR`, `outcome VARCHAR` (`same`, `changed`, `reordered`, `unstable`, `skipped` or `broken`), `detail VARCHAR`, `recorded_status INTEGER`, `status INTEGER`, `recorded_ms DOUBLE`, `duration_ms DOUBLE` |

Sends recorded requests to the current routes and compares the answers.

---

## Auth helpers

### `quackapi_create_api_key(auth_name, subject, …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | two `VARCHAR`, then by name: `name VARCHAR`, `scopes VARCHAR[]`, `expires_in INTERVAL` or `expires_at TIMESTAMPTZ`, `quota BIGINT` with `quota_per VARCHAR` (`'day'` or `'month'`, UTC) |
| **Returns** | `key_id`, `api_key` (shown only now), `subject`, `scopes`, `expires_at` |
| **Side effect** | Stores the **SHA-256** of the new key under the API_KEY scheme |

```sql
SELECT api_key FROM quackapi_create_api_key('site', 'alice', scopes := ['orders:read'], expires_in := INTERVAL 90 DAY);
```

Arguments can be columns of another table or request parameters. See [API keys](../guide/api-keys.md).

### `quackapi_rotate_api_key(key_id, …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `VARCHAR`, then by name: `grace INTERVAL` (how long the old key keeps working; default none), `expires_in` or `expires_at` for the new key |
| **Returns** | as `quackapi_create_api_key`, for the new key |

The new key has the old one's subject, scopes, quota and lifetime. Errors if the key is unknown, no longer works, or
was already rotated.

### `quackapi_revoke_api_key(key_id)`

| | |
|--|--|
| **Kind** | Scalar → `BOOLEAN` |
| **Returns** | `true`; `false` if there is no such key or it was revoked before |

The key stops at once and cannot be added again. Streams that it opened are closed.

### `quackapi_add_api_key(auth_name, raw_key, subject, …)`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | three `VARCHAR`, then the same named arguments as `quackapi_create_api_key` |
| **Returns** | `subject VARCHAR` |
| **Side effect** | Stores the **SHA-256** of `raw_key`. A key that exists gets these settings |

```sql
FROM quackapi_add_api_key('site', 'a-long-random-key', 'alice');
-- alice
```

For keys that clients already have. Errors if the scheme is missing or not `API_KEY`, or the key was revoked.

### `quackapi_api_keys()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `key_id`, `auth_name`, `subject`, `name`, `scopes`, `status` (`active`, `expired` or `revoked`), `created_at`, `expires_at`, `revoked_at`, `rotated_from`, `quota`, `quota_per`, `quota_used`, `quota_resets_at`, `requests`, `last_used_at`. Never the key or its hash |

### `quackapi_api_key_usage()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `key_id`, `route`, `day` (UTC), `requests`, `refused` (missing scope or quota used up), `last_used_at` |

One row per key, route and day, for 92 days.

---

### `quackapi_verify_auth(scheme, auth_string)`

| | |
|--|--|
| **Kind** | Scalar → struct |
| **Args** | `scheme VARCHAR`, `auth_string VARCHAR` |
| **Returns** | struct with at least `ok BOOLEAN`, `status INTEGER`, `claims_json VARCHAR`, and `reason VARCHAR`: why a token was refused, which HTTP clients are not told |

```sql
SELECT (quackapi_verify_auth('site', 'k-secret')).ok;     -- true
SELECT (quackapi_verify_auth('site', 'wrong')).status;    -- 401
```

---

### `quackapi_logins()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `name`, `path`, `issuer`, `client_id`, `callback`, `session`, `last_error`, `user_url`, `allow` — **never** the client secret |

`last_error` is why the latest failed login failed. `issuer` is `NULL` for a login without OpenID Connect, and `user_url`
for one with it. `allow` is the query that says who may enter.

---

### `quackapi_oauth_clients()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `client_id`, `name`, `redirect_uris`, `created_at` |

The AI assistants that have registered with the `OAUTH SERVER`. A `name` is the assistant's own word.

---

### `quackapi_oauth_grants()`

| | |
|--|--|
| **Kind** | Table function |
| **Returns** | `grant_id`, `auth_name`, `user`, `client_id`, `client_name`, `scope`, `created_at`, `last_used_at`, `expires_at` |

Which user allowed which assistant to act for them. `last_used_at` is the latest renewal, so it can be 10 minutes behind.
Tokens are never shown.

---

### `quackapi_revoke_oauth_grant(grant_id)`

| | |
|--|--|
| **Kind** | Scalar function |
| **Returns** | `BOOLEAN`: whether there was such a grant |

Ends a grant and its tokens at once.

---

### `quackapi_sign_token(scheme, claims, expires_in_seconds)`

| | |
|--|--|
| **Kind** | Scalar |
| **Args** | `scheme VARCHAR` (a `JWT` scheme with a `SECRET`), `claims` (a JSON object), `expires_in_seconds BIGINT` |
| **Returns** | `VARCHAR`, a signed HS256 token; NULL when an argument is NULL |

Adds `iat`, `exp`, and the scheme's `ISSUER` and `AUDIENCE`; naming one of those in `claims` is an error.

```sql
SELECT quackapi_sign_token('session', {'sub': 'alice'}::JSON, 3600);
```

See [Your own sessions](../guide/auth.md#your-own-sessions).

---

### `quackapi_hash_password(password)`

Scalar. A salted PBKDF2-SHA256 hash in Django's `pbkdf2_sha256` format, 600,000 rounds. See [Passwords](../guide/auth.md#passwords).

### `quackapi_verify_password(password, hash)`

Scalar. `true` when the password made the hash, otherwise `false`, also when either is `NULL`. A `NULL` hash takes as long
as a wrong password. Text that is not a hash, such as a password stored as it is, is an error.

---

## Request body

### `quackapi_body()`

The rows of an Arrow, CSV, NDJSON or Parquet request body, inside the handler of a route with
[`BODY ARROW`](ddl.md#arrow-request-bodies) or [the others](ddl.md#csv-ndjson-and-parquet-request-bodies). Its columns
are the ones the route declares, or the client's when it declares none. It is an error anywhere else.

```sql
CREATE ROUTE add_items POST '/items' BODY ARROW (id INTEGER, name VARCHAR) AS
INSERT INTO items SELECT * FROM quackapi_body();
```

### `quackapi_keep_file(path, folder, name)`

Scalar. Keeps a file that the request sent for a [`PARAM … FILE`](../guide/request-bodies.md#large-files-on-disk) under
`name` in `folder`, which must exist, and returns its new path. `path` must be that of such a file; `NULL` gives `NULL`. A
file that is there already is never replaced: the answer is 409. A `name` with a slash, backslash, colon or control
character, or with a dot in front, is a 422. Only the server's user can read the kept file. It is removed again when the
request fails.

```sql
CREATE ROUTE keep_video POST '/videos' PARAM video FILE AS
SELECT quackapi_keep_file($video.path, '/srv/videos', $video.filename) AS path;
```

## Errors

### `quackapi_error(status, detail [, headers])`

Scalar that never returns: it ends the request with this status (400 to 599) and `{"detail": detail}`. `headers` is a
`MAP` or `STRUCT`. See [Errors from a handler](../guide/headers-cookies-redirects.md#errors-from-a-handler), and
[how to check something first](../guide/headers-cookies-redirects.md#check-something-first): DuckDB can skip a check
that is joined to the data.

---

## Queue

### `quackapi_enqueue(queue, payload [, max_attempts [, priority]], key := …, run_at := …)`

| | |
|--|--|
| **Kind** | Scalar |
| **Args** | `queue VARCHAR`, `payload VARCHAR` or `JSON`, optional `max_attempts INTEGER` (`NULL`: the queue's), optional `priority INTEGER` (default 0; higher runs first) |
| **Named** | `key`: jobs with the same key run one after another in a [SQL queue](../guide/queue.md#queues-that-run-sql). `run_at TIMESTAMPTZ`: not before this time |
| **Returns** | `job_id BIGINT` |

```sql
SELECT quackapi_enqueue('default', '{"task":"email"}');
-- 1
```

---

### `quackapi_queue_runs([queue])`

Every run of the jobs in queues [`WITH (run = 'sql')`](../guide/queue.md#queues-that-run-sql): `job_id, queue, attempt,
started_at, elapsed_ms, status, error, answer, sql, job_status, key`. `answer` is the last result as JSON, up to 64 KB.

---

### `quackapi_dequeue(queue [, n])`

| | |
|--|--|
| **Kind** | Table function |
| **Args** | `queue VARCHAR`, optional `n INTEGER` (default 1, max 1000) |
| **Returns** | `id`, `queue`, `payload`, `status`, `attempts`, `max_attempts`, `visible_at`, `last_error`, `delivery_generation` |

```sql
SELECT id, payload, status FROM quackapi_dequeue('default', 10);
```

---

### `quackapi_ack(queue, job_id, delivery_generation)`

| | |
|--|--|
| **Kind** | Scalar |
| **Args** | `queue VARCHAR`, `job_id BIGINT`, `delivery_generation BIGINT` |
| **Returns** | `BOOLEAN` — true if job was `running` and marked `done` |

```sql
SELECT quackapi_ack('default', 1, 1);  -- true when generation 1 is still leased
```

---

### `quackapi_nack(queue, job_id, delivery_generation [, requeue [, error]])`

| | |
|--|--|
| **Kind** | Scalar |
| **Args** | `queue VARCHAR`, `job_id BIGINT`, `delivery_generation BIGINT`, optional `requeue BOOLEAN` (default true), optional `error VARCHAR` |
| **Returns** | `VARCHAR` new status (`pending` or `dead`) |

```sql
SELECT quackapi_nack('default', 1, 1, true, 'try_again');  -- pending or dead
SELECT quackapi_nack('default', 1, 1, false, 'no_retry');  -- dead
```

---

### `quackapi_renew(queue, job_id, delivery_generation)`

| | |
|--|--|
| **Kind** | Scalar |
| **Args** | `queue VARCHAR`, `job_id BIGINT`, `delivery_generation BIGINT` |
| **Returns** | `BOOLEAN` — true when the active lease was renewed |

```sql
SELECT quackapi_renew('default', 1, 1);
```

---

### `quackapi_async_jobs()`

The [background jobs](../guide/background-jobs.md) of `ASYNC` routes → `job_id, route, subject, status, attempts,
max_attempts, error, progress, message, created_at, finished_at, queue, queue_job_id`. `status` is `queued`, `running`,
`done` or `failed`, as at `/jobs/<id>`. `queue_job_id` is the row's `id` in `quackapi_jobs`. Times are UTC.

### `quackapi_job_progress(job_id, percent [, message])`

Scalar for an `ASYNC` handler: stores how far `$job_id` is, from 0 to 100, for `GET /jobs/<id>`. Seen at once, before the
handler ends. `false` when the job has ended.

### `quackapi_run_route(name [, params [, claims]])`

Scalar: runs a route by its name without a sign-in, scope or rate limit, and returns the body of its answer as
`VARCHAR`. A 4xx or 5xx is an error. `params` and `claims` are JSON objects. Without `claims`, nobody is signed in. For
an `ASYNC` route it starts the job. It runs on its own connection and commits by itself. See
[scheduled routes](../guide/scheduled-routes.md).

---

## Webhooks

See [webhooks](../guide/webhooks.md).

### `quackapi_send_webhook(webhook, payload [, url [, endpoint]])`

Stores a message for a running server to sign and send. `payload` is JSON. `url` is for a webhook created without one,
and `endpoint` is your own ID of the receiver there.
Returns the job's id in `quackapi_jobs`. Delivered at least once. The message is stored even if the calling
transaction rolls back.

### `quackapi_webhook_secret(webhook, url [, endpoint])`

The secret for one address of a webhook created without `URL`. Pass an `endpoint` ID when customers enter addresses
themselves: without it, all who enter the same address get [the same secret](../guide/webhooks.md#addresses-that-your-customers-choose).

### `quackapi_webhooks()`

→ `name, url, queue, timeout_sec, allow_http, allow_private_addresses`. Secrets are never listed.

---

## Durable table

### `quackapi_jobs`

Created on first `CREATE QUEUE`. Ordinary catalog table:

| Column | Role |
|--------|------|
| `id` | Job id |
| `queue` | Queue name |
| `payload` | VARCHAR JSON text |
| `status` | `pending` / `running` / `done` / `dead` |
| `attempts`, `max_attempts` | Retry bookkeeping |
| `visible_at` | Lease / backoff timestamp |
| `last_error` | Last nack message |
| `priority` | Higher runs first; default 0 |

```sql
SELECT id, payload, status FROM quackapi_jobs WHERE status = 'done';
```

---

### `quackapi_webhook_attempts`

Created on first `CREATE WEBHOOK`. One row for each attempt to send a message: `job_id, attempt, webhook, url, sent_at,
status, duration_ms, error, answer`. Rows go when their message does.

---

## Outbound calls and local execution

The scalar forms of these functions return a struct. Do not write `unnest(quackapi_post(…))`: DuckDB copies the call for
every field, so **it runs once per field**. Use the table form, `FROM quackapi_post(…)`, or keep the struct first:
`WITH r AS MATERIALIZED (SELECT quackapi_post(…) AS r) SELECT unnest(r) FROM r`.

### `quackapi_fetch(method, url[, body[, headers[, content_type]]])`

One HTTP call, as a scalar or as a table: `FROM quackapi_fetch(…)`. The [guide](../guide/call-other-services.md) has
examples.

| Argument | Meaning |
|----------|---------|
| `method VARCHAR` | GET, HEAD, OPTIONS, POST, PUT, PATCH or DELETE, in any letter case |
| `url VARCHAR` | `http://…`, or `https://…` with `httpfs` or `curl_httpfs` loaded. Over `https://` there is no PATCH, and a body only with POST and PUT |
| `body` | VARCHAR, JSON or BLOB; NULL for none |
| `headers MAP(VARCHAR, VARCHAR)` | A header with a NULL value is not sent |
| `content_type VARCHAR` | By default the `Content-Type` of `headers`, or else `application/json` for text and JSON and `application/octet-stream` for a BLOB |

These options go by name only. `quackapi_get` and `quackapi_post` take them too:

| Option | Default | Meaning |
|--------|---------|---------|
| `response_format` | `'raw'` | `'arrow'` or `'parquet'` decodes such an answer, as described for `quackapi_post` |
| `timeout_ms` | `quackapi_http_timeout_ms` | For the whole call with its retries, and in a lane for each try. An earlier deadline of the query or the request wins |
| `retries` | `0`; in a lane its `retry_refused`, for refused calls | How often to try again, up to 10, after a failed connection, 429, 502, 503 or 504. Pauses start at half a second, double up to 30 seconds, vary at random and are never shorter than `Retry-After`. A pause that would pass the deadline is not begun: the last answer is returned |
| `retry_unsafe` | `false` | Allows `retries` with POST and PATCH without an `Idempotency-Key` header |
| `public_only` | `false` | Refuses private, loopback and link-local addresses and follows no redirect. For addresses that come from users |
| `lane` | none | Waits for a turn in this [lane](../guide/self-dispatch.md#lanes-how-much-at-once), until the deadline of the query or the request. A call whose turn did not come has `status` 0 and an `error` |

Returns `status INTEGER, reason VARCHAR, body VARCHAR, headers MAP, error VARCHAR, reused_connection BOOLEAN, body_blob
BLOB, columns, rows, started_at TIMESTAMPTZ, elapsed_ms DOUBLE, attempts INTEGER`, as `quackapi_post` does. A failed connection or a refused address is `status` 0 with an `error`,
and no SQL error. A NULL `method` or `url` gives NULL in the scalar form.

### `quackapi_fetch_events(method, url[, body[, headers]])`

The [server-sent events](https://html.spec.whatwg.org/multipage/server-sent-events.html) of an answer, each as a row as
soon as it arrives. `http://` only.

| Column | Meaning |
|--------|---------|
| `data VARCHAR` | The event's data, or the whole body of an answer other than 2xx |
| `event VARCHAR`, `id VARCHAR` | NULL when the event has none |
| `status INTEGER` | Of the answer; `0` when there was none |
| `error VARCHAR` | Set in the last row when the connection failed or broke off, with `data` NULL |

Named options: `content_type`, `retries`, `retry_unsafe`, `public_only` and `lane` as for `quackapi_fetch`, and
`timeout_ms`, which here is the longest wait for the next piece. Retries happen only before the first row, and a turn in
a lane lasts until the last row has arrived. One event is at most `quackapi_max_response_bytes`; the whole answer has no
limit. The arguments may come from other tables or a subquery. A column that has the name of an option is then taken for
that option. With columns of another table, equal rows of arguments share one call, and the rows come
when the last call is over; a subquery in parentheses keeps them coming.

### `quackapi_fetch_lines(method, url[, body[, headers]])`

The same for an answer in lines, such as NDJSON. Columns `line, status, error`. Lines end with `\n`, `\r\n` or `\r`,
which are not part of `line`.

### `quackapi_openapi_macros(document, schema_name[, base_url[, auth]])`

Reads the OpenAPI 3.0 or 3.1 document of another service and writes a macro for each operation. It makes nothing by
itself; the [guide](../guide/call-other-services.md#sql-functions-from-an-openapi-document) shows how to run all rows.

| Argument | Meaning |
|----------|---------|
| `document VARCHAR` | The document as JSON. For a file: `(SELECT content FROM read_text('api.json'))` |
| `schema_name VARCHAR` | Where the macros go. The schema has to exist when the statements run. One that is searched without its name, such as `main`, is refused |
| `base_url VARCHAR` | The default server address in the macros, instead of the first of the document's `servers` |
| `auth VARCHAR` | A SQL expression for the macros' `auth` argument when a call leaves it out, such as `'getenv(''KEY'')'` |

Returns `name, method, path, summary, note, statement`, all `VARCHAR`. `statement` is `CREATE OR REPLACE MACRO …`, and
NULL when the operation cannot be called; `note` says why, or what the macro leaves out. Texts of the document become
quoted literals and names of letters, digits and `_`, never SQL.

### `quackapi_post(url, body[, content_type[, headers]], response_format := 'raw', timeout_ms := …)`

Both scalar and table forms return `status, reason, body, headers, error,
reused_connection, body_blob, columns, rows`. The table form, `FROM
quackapi_post(…)`, takes `content_type` and `headers` only by name. Without
`content_type`, a `Content-Type` among the `headers` counts, or else
`application/json`. `body_blob` preserves exact bytes;
`body` is NULL for invalid UTF-8. `columns` is NULL unless `response_format`
requests native decoding, and is then a `LIST<STRUCT(name VARCHAR, type TYPE)>`
with DuckDB's native logical types (for example, display a type as text with
`columns[1].type::VARCHAR`). `rows` is likewise NULL unless native
decoding is requested, and is then a `LIST<VARIANT>` that preserves DuckDB types.
Successful empty results retain their schema in `columns` and have an empty
`rows` list. The default
format is `raw`; `arrow` decodes Arrow IPC streams and `parquet` decodes Parquet
responses. These modes set the matching `Accept` header. A supplied header must
allow that media type with positive quality, respecting more specific refusals;
compatible wildcard or weighted headers are narrowed to the selected format.
They decode only successful
responses with the matching `Content-Type`; a decode failure is recorded in
`error` while the original status and `body_blob` remain available. The body and
native serialized `{columns, rows}` result are each limited by
`quackapi_max_response_bytes`. Parquet
decoding uses a uniquely named DuckDB temporary file because the native reader
accepts paths; it is removed after each decode. The keyword-only positive
`timeout_ms` overrides `quackapi_http_timeout_ms` for one call without extending
the enclosing query deadline. NULL input produces a NULL scalar receipt.

```sql
SELECT status, body_blob
FROM quackapi_post('https://api.example.com/jobs', '{"run":true}',
                  content_type := 'application/json', timeout_ms := 120000);
```

### `quackapi_get(url[, headers], response_format := 'raw', timeout_ms := …)`

Outbound GET with the same pooled client, deadlines, receipt shape, and
native decoding as `quackapi_post`. Both scalar and table forms return
`status, reason, body, headers, error, reused_connection, body_blob,
columns, rows`. The table form, `FROM quackapi_get(…)`, takes `headers` only by
name. GETs share the POST connection pool: the pool is keyed by
origin, not method, so a poll loop GETting and a handler POSTing to the
same upstream reuse connections instead of each paying the un-pooled
setup. There is no body parameter — a GET with a body is refused by
having no way to supply one. `response_format`, `timeout_ms`, and the
`quackapi_max_response_bytes` cap behave exactly as for POST.

Both take `lane := 'name'`: the call waits for its turn in that [lane](../guide/self-dispatch.md#lanes-how-much-at-once)
and is sent again after a 429. Their receipts end with `started_at`, `elapsed_ms` and `attempts`.

```sql
SELECT status, body_blob FROM quackapi_get(
  'https://api.example.com/rows?since=2026-12-01',
  headers := MAP {'Authorization': 'Bearer ' || $token},
  timeout_ms := 30000);

SELECT status, columns, rows FROM quackapi_get(
  'https://api.example.com/export.arrow', response_format := 'arrow');
```

### `quackapi_lanes()`

Lists the [lanes](../guide/self-dispatch.md#lanes-how-much-at-once), with their limits, how many statements and calls run
and wait in each, how many it started, and how often a server refused one.

### `quackapi_http_pool()`

Reports `host, idle, dialed, reused` per origin. Retention is bounded to 64 idle
clients per origin, 256 idle clients overall, and 256 origin entries.

### `quackapi_run(args, stdin := …, timeout_ms := …, cwd := …, env := MAP {…}, lane := …)`

Runs a program that `quackapi_run_programs` allows, without a shell: `args VARCHAR[]` is its name and its arguments, as
they are. Both the scalar and the table form return `exit_code INTEGER, stdout VARCHAR, stdout_blob BLOB, stderr
VARCHAR, duration_ms DOUBLE, error VARCHAR`. A program that fails, does not start or takes too long is a row, not an SQL
error. It ends with the query that started it. In a `lane` it
waits for its turn first and holds it until it has ended. Not on Windows. See [running programs](../guide/run-programs.md).

```sql
SET GLOBAL quackapi_run_programs = ['wc'];
SELECT exit_code, stdout FROM quackapi_run(['wc', '-w'], stdin := 'three small words');
```

### `quackapi_run_lines(args, stdin := …, timeout_ms := …, cwd := …, env := MAP {…}, lane := …)`

Table function: `line BIGINT, stream VARCHAR, text VARCHAR, exit_code INTEGER`, one row for each line of output, as soon
as the program writes it. `stream` is `stdout` or `stderr`. The last row has `stream` = `exit` and the exit code, or in
`text` why there is none. In a [streamed answer](../guide/run-programs.md#the-output-of-a-build-live) each line is sent
at once.

### `quackapi_selfdispatch(sql, params := …, timeout_ms := …, lane := …, rollback := …)`
### `quackapi_selfdispatch(statements, …, keep_going := …)`

Scalar/table execution of a SQL batch on a fresh local connection, returning
`status, reason, body, headers, error, reused_connection, body_blob, columns, rows, started_at, elapsed_ms, attempts`.
A list of statements runs in order on one connection and returns a list of receipts. The
[self-dispatch guide](../guide/self-dispatch.md) shows every named argument.
`columns` is `LIST<STRUCT(name VARCHAR, type TYPE)>` and retains native names and
logical types for successful results, including
empty results; `rows` contains native `VARIANT` row objects. Statements run in order and the final result
answers. Errors stop the batch; earlier statements are not automatically rolled
back. Policy-bound databases fail closed with 403. Caller deadlines and response
budgets propagate into nested execution; NULL scalar input produces NULL.

This runs with the SQL caller's privileges and does not apply route auth,
middleware, rate limits, or access logging. See the [guide](../guide/sql-over-http.md)
for execution scheduling, visibility and error details.

---

## Other registered functions

These public functions are registered by the extension in addition to the
server, registry, auth, queue, and outbound HTTP surfaces above.

| Function | Signature / returns |
|----------|--------------------|
| `quackapi_request` | `quackapi_request(method VARCHAR, path VARCHAR [, body VARCHAR], headers := MAP, access_log := ANY, log_level := VARCHAR, slow_request_ms := BIGINT, log_headers := VARCHAR, log_query := BOOLEAN, query_timeout_ms := BIGINT, max_response_bytes := BIGINT)` → `status INTEGER, body BLOB, content_type VARCHAR, headers MAP(VARCHAR, VARCHAR)`; no TCP listener is required. Access logging defaults to off; `true` enables stderr JSON and a table name selects a table sink. `log_level` inherits the session setting (default `info`); the default slow threshold is `1000` ms |
| `quackapi_middlewares()` | → `name, phase, group_name, handler_sql, registration_order` |
| `quackapi_graphql_tables()` | → `mode, table_name, writes, route_name` |
| `quackapi_graphql_relations()` | → `name, table_name, columns, referenced_table, referenced_columns, inverse` |
| `quackapi_graphql_routes()` | → `name, method, path, tables, require_auth, limit, writable_tables, max_depth, max_rows, introspection, routes, require_scope` |
| `quack_from_routes(framework VARCHAR, path VARCHAR)` | → `method, path, handler_name, file, start_line, evidence` |
| `quack_from_models(framework VARCHAR, path VARCHAR)` | → `model_name, field_name, field_type, is_required, is_optional, has_default, default_expr, file, field_line` |

---

## Settings

| Setting | Meaning |
|---------|---------|
| `SET quackapi_cors_origins = '*' \| 'https://a,https://b'` | CORS allow list; empty = off |
| `SET quackapi_memory_limit = '4GB' \| '512MB' \| …` | Serve memory preference when named param omitted |
| `SET quackapi_log_level = 'silent' \| 'error' \| 'warn' \| 'info' \| 'debug'` | Serve log verbosity; default `info` |
| `SET quackapi_request_ring = N` | Recent TCP requests retained by `quackapi_requests()`; default `10000`, maximum `1000000`, `0` disables |
| `SET quackapi_log_headers = 'authorization,x-tenant-id'` | Access-log request-header allowlist; default empty and denylisted values are redacted |
| `SET quackapi_log_query = true\|false` | Preserve a redacted raw query in access logs; default `false` |
| `SET quackapi_compression = 'auto' \| 'gzip' \| 'zstd' \| 'off'` | Response compression; default `auto` |
| `SET quackapi_compression_min_bytes = N` | Minimum response size; default `1024` |
| `SET quackapi_http_client = 'auto' \| 'curl' \| 'httplib'` | Outbound httpfs client preference (default `auto` → curl_httpfs) |
| `SET quackapi_http_timeout_ms = N` | Default timeout of a call to another server; default `600000` ms, with shorter outer deadlines taking precedence |
| `SET quackapi_pg_dsn = '…'` | Retired; a nonempty value triggers a migration error. Use `ATTACH … (TYPE postgres)`. |
| `SET quackapi_query_timeout_ms = N` | Query execution budget; default `30000` |
| `SET quackapi_max_response_bytes = N` | Uncompressed response cap; default `16777216` |
| `SET quackapi_max_request_bytes = N` | Server upload ceiling; default `8388608`, maximum `1073741824`; routes without an explicit override still use 8 MiB |
| `SET quackapi_max_pending_requests = N` | Open connections beyond the workers; default `10000` |
| `SET quackapi_max_streams = N` | Open event streams, WebSockets and streamed answers; default `1000` |
| `SET GLOBAL quackapi_keep_database_sessions = false` | Reset the Postgres or MySQL connection, and open the SQLite file again, for every request of a [single `postgres_query`, `mysql_query` or `sqlite_query` route](../guide/postgres.md#the-fastest-way-to-write-a-route); default `true` hands the connection or the open file to the next request as it is |
| `SET GLOBAL quackapi_cache_max_bytes = N` | Memory for [cached answers](../guide/cache.md); default `67108864`, `0` keeps none |
| `SET quackapi_error_format = 'detail' \| 'problem'` | The form of error answers; default `detail` |
| `SET GLOBAL quackapi_run_programs = ['git', '/srv/app/bin/resize']` | Programs that [`quackapi_run`](../guide/run-programs.md) may start; default none. Names are looked up in `PATH` once, when you set it. Requests cannot change it |
| `SET quackapi_job_workers = N` | Threads of each server that run `ASYNC` handlers; default `2`, at most `64`. `0`: no background work, and no webhooks are sent |
| `SET quackapi_max_queued_jobs = N` | Jobs that may wait in the queue of an [`ASYNC` route](../guide/background-jobs.md#workers) before it answers 503; default `10000` |
| `SET quackapi_selfdispatch_max_threads = N` | Process-wide self-dispatch task admission cap (no private worker threads); exhausted admission runs inline; default `256`, `0` always inline |
| `SET quackapi_max_nesting_depth = N` | How many `quackapi_selfdispatch` and `quackapi_request` calls may nest inside one another; a deeper dispatch returns a 422 receipt, a deeper request a 508 response; default `32`, must be positive |
| `SET quackapi_graphql_allow_all = true\|false` | Put every table of the schema `main` at `/graphql`, for anyone to read; default `false` |
| `SET GLOBAL quackapi_graphql_max_depth = N` | Levels of nested fields in one GraphQL query; default `10` |
| `SET GLOBAL quackapi_graphql_max_rows = N` | Rows one GraphQL query may ask for, counting each list at its `limit`; default `100000` |
| `SET GLOBAL quackapi_graphql_introspection = true\|false` | Whether clients can read the GraphQL schema; default `true` |

```sql
SET quackapi_cors_origins = '*';
SET quackapi_memory_limit = '4GB';
SET quackapi_http_client = 'auto';
SET quackapi_compression = 'auto';
SET quackapi_compression_min_bytes = 1024;
```

---

## Built-in HTTP paths (not functions)

Served automatically when any `quackapi_serve` is listening:

| Path | Role |
|------|------|
| `GET /openapi.json` | OpenAPI 3.1 |
| `GET /docs` | Swagger UI |
| `GET /redoc` | ReDoc |

See [OpenAPI guide](../guide/openapi.md).
