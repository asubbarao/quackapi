# Outbound HTTP and curl_httpfs

quackapi’s **inbound** server uses DuckDB’s bundled httplib. That is intentional
and unchanged by this document.

**Outbound** HTTP (anything a route handler fetches via `read_text` /
`read_json` / `read_parquet` / `read_csv` over `https://`, and C++ token-exchange
via `QuackapiHttpFetch`) goes through DuckDB’s shared `HTTPUtil` layer — never
the `curl` CLI.

## Calling another service from a route

A handler that calls an upstream API — an LLM, a payment gateway, a webhook —
gets a **pooled** connection. The pool lives for the process, so the second
request to a host does not re-dial.

```sql
CREATE ROUTE ask POST '/ask' AS
  SELECT (quackapi_post(
    'http://127.0.0.1:11434/api/generate',
    to_json({model: $model::VARCHAR, prompt: $prompt::VARCHAR, stream: false})::VARCHAR
  )).body AS answer;
```

### An LLM's answer while it is being written

`quackapi_post` waits for the whole answer, so a route can only send it on when it is finished, also with `FORMAT sse`.
What does pass pieces on as they arrive is a [mount](guide/from-fastapi.md):

```sql
CREATE MOUNT llm AT '/llm' TO 'http://127.0.0.1:9000' REQUIRE site;
```

```sh
curl -N http://127.0.0.1:8000/llm/chat -H 'X-API-Key: k-secret' -H 'Content-Type: application/json' -d '{"stream": true}'
# data: {"delta": "Du"}        each line as soon as the LLM sends it
# data: {"delta": "cks"}
```

The client then writes the whole request. To add a prompt made from your tables, mount a small service that asks a route
of yours for the prompt, calls the LLM with streaming on, and copies its lines to the client. quackapi still does the
sign-in, the scopes and the quotas. A mount needs `http://`, so a provider on the internet is reached through such a
service too.

### Try again when the other service is busy

A recursive query calls up to three times, and stops at the first good answer:

```sql
CREATE ROUTE summary POST '/summary' ENVELOPE object AS
WITH RECURSIVE tries(n, answer) AS (
  SELECT 1, quackapi_post('http://127.0.0.1:9000/summary', $body, timeout_ms := 5000)
  UNION ALL
  SELECT n + 1, quackapi_post('http://127.0.0.1:9000/summary', $body, timeout_ms := 5000) FROM tries
  WHERE n < 3 AND (coalesce(answer.status, 0) IN (0, 429) OR answer.status >= 500)
)
SELECT CASE WHEN answer.status = 200 THEN answer.body ELSE quackapi_error(502, 'The other service is busy') END AS summary
FROM tries ORDER BY n DESC LIMIT 1;
```

The tries follow each other at once: SQL cannot wait, so this helps with a dropped connection and not with a `429` that
lasts. For work that can wait, a [webhook](guide/webhooks.md#sending) or a [queue](guide/queue.md) tries again with growing
pauses.

| Function | Role |
|----------|------|
| `quackapi_post(url, body[, content_type[, headers]], response_format := 'raw', timeout_ms := …)` | Scalar or table POST (`content_type` defaults to `application/json`); both forms return exact `body_blob` bytes, `columns LIST<STRUCT(name VARCHAR, type TYPE)>`, and `rows LIST<VARIANT>`. `arrow` and `parquet` decode native response types; raw/default and failures leave `columns`/`rows` NULL |
| `quackapi_get(url[, headers], response_format := 'raw', timeout_ms := …)` | The same for GET, with the same connection pool and result columns |
| `quackapi_http_pool()` | per-origin `host, idle, dialed, reused` |
| `quackapi_selfdispatch(sql)` | the receipt `quackapi_post` gives from an exec route, computed in-process — see [`quackapi_selfdispatch`](guide/sql-over-http.md#quackapi_selfdispatchsql-the-exec-route-without-http) |

The pool retains at most 64 idle clients per origin, 256 idle clients overall,
and 256 origin entries; overflow clients are not retained for reuse.

The plain-HTTP client keeps connections across route executions. See
[EXTENSION_OVERLAP.md](EXTENSION_OVERLAP.md) for a comparison with DuckDB's remote
readers and the community `http_request` extension.

`http://` uses the vendored httplib client, which implements POST — no companion
extension needed. `https://` goes through `HTTPUtil`, pooled the same way, so
`LOAD curl_httpfs` (or `httpfs`) supplies TLS.

Enable `quackapi_serve(..., cancel_on_disconnect := true)` to interrupt ordinary
route SQL when the downstream socket closes and abort a blocked plain-HTTP POST.
This is opt-in because socket EOF also includes a client deliberately half-closing
its write side. The HTTPS `HTTPUtil` interface has no portable abort hook, so a
blocked HTTPS call remains bounded by its configured timeout.

Per-call outbound timeouts cap only the HTTP wait. They do not extend the
enclosing query or route's `query_timeout_ms`; the earlier deadline wins. A
client disconnect closes the response path, but does not guarantee that an
already-submitted upstream job is cancelled. Call the upstream cancellation
API when stopping remote work is required.

Pass a keyword-only timeout in milliseconds to either the scalar or table form.
An explicit value overrides `quackapi_http_timeout_ms` for that call, but still
cannot exceed the outer deadline:

```sql
SELECT (quackapi_post('https://api.example.com/jobs', $body::VARCHAR,
                      timeout_ms := 120000)).body_blob;

SELECT status, body_blob
FROM quackapi_post('https://api.example.com/jobs', '{"run":true}',
                   content_type := 'application/json', timeout_ms := 120000);
```

`body_blob` always preserves the response bytes. The compatibility `body`
field is `NULL` when those bytes are not valid UTF-8; otherwise it contains the
same response decoded as text.

Both are `VOLATILE`: DuckDB constant-folds a literal-argument call otherwise, and
`FROM range(1000)` would issue one request while reporting 1000 rows.

## Batteries default: `curl_httpfs`

On every `quackapi_serve()`, batteries **prefer** the community
[curl_httpfs](https://github.com/dentiny/duckdb-curl-filesystem) extension as
the outbound HTTP client:

- libcurl **connection pooling**
- **HTTP/2**
- **async** network IO
- **100% compatible** with httpfs (`SET httpfs_client_implementation=…`)

Flow (same pattern as auto-LOAD companions):

1. Best-effort `LOAD` / `INSTALL` **httpfs**
2. `INSTALL curl_httpfs FROM community` + `LOAD curl_httpfs` (if not already loaded)
3. `SET httpfs_client_implementation = 'curl'`
4. Log `quackapi.http_client=curl` and record `http_client=curl` on `/healthz`
   and `quackapi_servers()`

A web-framework server that fetches remote data needs a production-grade pooled
client. DuckDB’s default httplib client opens a connection per request.

### Platform coverage

Community `description.yml` for curl_httpfs excludes:

| Excluded | Available (ships binaries) |
|---|---|
| `wasm_mvp`, `wasm_eh`, `wasm_threads` | `linux_amd64`, `linux_arm64`, … |
| `windows_amd64`, `windows_amd64_mingw`, `windows_amd64_rtools` | `osx_amd64`, `osx_arm64` |

### Preference semantics (`http_client`)

| Surface | Values | Default |
|---|---|---|
| `quackapi_serve(…, http_client := '…')` | `auto` \| `curl` \| `httplib` | `auto` |
| `SET quackapi_http_client = '…'` | same | `auto` |

Named param wins over the SET.

| Value | Behavior |
|---|---|
| **`auto`** | Prefer curl_httpfs. If INSTALL/LOAD fails, **fall back to httplib** and report **loudly**: stderr line, `/healthz` `http_client` + `http_client_reason`, `quackapi_servers()`. |
| **`curl`** | **Require** curl_httpfs. If INSTALL/LOAD fails, **serve fails** (no silent fallback). Production guarantee. |
| **`httplib`** | Skip curl_httpfs install; force stock client. Logs `reason=operator_forced`. |

```sql
-- Default (prefer curl_httpfs; loud fallback if unavailable)
SELECT * FROM quackapi_serve(8000);

-- Production: require curl_httpfs or refuse to serve
SELECT * FROM quackapi_serve(8000, http_client := 'curl');

-- Explicit stock client (dev / unsupported platform)
SELECT * FROM quackapi_serve(8000, http_client := 'httplib');

SET quackapi_http_client = 'curl';
SELECT * FROM quackapi_serve(8001);
```

### auto fallback (loud, never silent)

When `http_client` is `auto` and curl_httpfs cannot install/load:

```text
quackapi.http_client=httplib reason=curl_httpfs_unavailable WARN=auto_fallback …
```

`/healthz` then reports:

```json
{"status":"ok", …, "http_client":"httplib", "http_client_reason":"curl_httpfs_unavailable"}
```

`quackapi_servers()` has the same `http_client` / `http_client_reason` columns.

### Production recommendation

On **linux** and **osx** (platforms where community curl_httpfs ships), production
should either:

1. **`http_client := 'curl'`** (or `SET quackapi_http_client = 'curl'`) so serve
   fails closed if the pooled client is missing, **or**
2. Keep `auto` but **alert on** `/healthz` when
   `http_client_reason == "curl_httpfs_unavailable"`.

Do not ship concurrent outbound https under silent httplib fallback.

### Confirm the active client

```sql
-- After serve
SELECT host, port, listen_url, http_client, http_client_reason
FROM quackapi_servers();

-- Readiness JSON includes the same fields
-- GET /healthz → {"status":"ok", …, "http_client":"curl", "http_client_reason":""}

-- Active HTTPUtil name (MultiCurl / HTTPFS-Curl after curl_httpfs, Built-In otherwise)
SELECT curl_httpfs_http_util_name();
```

### Manual load (optional)

Batteries already do this on serve. Manual load is still fine for non-serve
sessions:

```sql
INSTALL curl_httpfs FROM community;
LOAD curl_httpfs;
SET httpfs_client_implementation = 'curl';  -- or leave default MultiCurl
LOAD quackapi;
```

### Transparent acceleration for SQL handlers

Route handlers are ordinary SELECTs. If they call httpfs surfaces, the active
client speeds them up with no quackapi change:

```sql
CREATE ROUTE proxy GET '/proxy' AS
SELECT content FROM read_text('https://example.com/data.json');
```

See [`examples/proxy_curl_httpfs.sql`](../examples/proxy_curl_httpfs.sql).

### C++ outbound (OAuth/OIDC)

Use `QuackapiHttpFetch` (`src/quackapi_http_fetch.{hpp,cpp}`). It only depends
on core `HTTPUtil` headers. When curl_httpfs is loaded (including via
batteries), token-exchange POSTs use the curl client automatically. When only
the built-in util is active, POST fails fast with a message to load curl_httpfs.

## What not to do

| Anti-pattern | Why |
|---|---|
| Hard-link libcurl / curl_httpfs into quackapi | Separate extension; composition is `SetHTTPUtil` |
| `system("curl ...")` / subprocess | No secrets integration, no pool, unsafe |
| Replace the **inbound** httplib server with curl_httpfs | curl_httpfs is the **client** layer only |
| Rely on silent httplib when you need production pool/HTTP2 | Use `http_client := 'curl'` or alert on `http_client_reason` |

## Load order

1. `LOAD quackapi` then `quackapi_serve` (batteries prefer curl_httpfs for you), **or**
2. `LOAD curl_httpfs` then `LOAD quackapi` then serve

Either order works for SQL handlers as long as the curl client is active before
the request that performs outbound I/O.
