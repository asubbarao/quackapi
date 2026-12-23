# quackapi — Community Extensions documentation

> Source reference for the [DuckDB extension page](https://duckdb.org/community_extensions/extensions/quackapi).
> The hosted page is generated from `duckdb/community-extensions`, not this file.
> Repository documentation follows this checkout; community installation follows
> the registry's exact commit pin and successful signed builds.

---

## Overview

**quackapi** is a FastAPI-class HTTP framework that runs **inside** DuckDB.

- **Routes are DDL** (`CREATE ROUTE`).
- **Handlers are SQL** (the query *is* the endpoint).
- **Validation is DuckDB’s type system** — cast failures become FastAPI-shaped **422** bodies.
- **One process** serves as the database and the HTTP server. Load companion
  community extensions (`pdf`, `tera`, `fakeit`, `cronjob`, `curl_httpfs`, …)
  and the same process can also render HTML, redact PDFs, crawl pages, and
  schedule SQL workers — no microservice mesh.

```
browser → DuckDB [ quackapi · pdf · tera · fakeit · webbed · cronjob · … ]
```

**Prior art:** PostgREST / Supabase, Datasette, Hasura, Oracle APEX.  
**Difference:** an embedded OLAP engine as the entire backend surface, with
`CREATE ROUTE` instead of a separate app runtime.

**Showcase:** *Closure* — a PDF redaction-review app — boots with
`LOAD quackapi` + `CREATE ROUTE` + `quackapi_serve`, using `pdf` for word boxes
and `pdf_redact`, `tera` for `… AS html` pages, and ordinary tables for audit.
Zero external app servers.

---

## Install

**DuckDB v2.0.0** required (community CDN path is versioned).

```sql
INSTALL quackapi FROM community;
LOAD quackapi;
```

| Platform | Repository build target |
|----------|------------------|
| `linux_amd64`, `linux_arm64` | supported |
| `osx_amd64`, `osx_arm64` | supported |
| `windows_amd64` | supported (MSVC) |
| `wasm_*`, Windows MinGW/rtools/arm64 | excluded |

Build support does not establish that a particular commit is already on the
community CDN. The [registry descriptor](https://github.com/duckdb/community-extensions/blob/main/extensions/quackapi/description.yml)
selects the published source. See [migration notes](MIGRATION.md) for API changes.

From source (any platform, including Windows MSVC):

```sh
git clone --recurse-submodules https://github.com/asubbarao/quackapi
cd quackapi && GEN=ninja make release
./build/release/duckdb -unsigned
```

```sql
LOAD 'build/release/extension/quackapi/quackapi.duckdb_extension';
```

> `CREATE ROUTE` is a **parser extension** registered at `LOAD` time. Run `LOAD`
> before route DDL in a sequential session (interactive shell or stdin). A single
> `duckdb -c "LOAD …; CREATE ROUTE …"` can parse the route before load completes.

---

## The CREATE ROUTE model

```sql
CREATE [OR REPLACE] ROUTE <name> <METHOD> '<pattern>'
  [STATUS <n>]
  [REQUIRE <auth>]
  [GROUP <group> | IN GROUP <group>]
  [BODY SCHEMA '<json-schema>']
  [BODY TYPE '<duckdb-json-structure>']
  [WITH (max_request_bytes = <bytes>)]
  [PARAM <name> [<type>] [HEADER|COOKIE|QUERY [wire-name]]
         [DEFAULT <lit>] [GE|GT|LE|LT <n>] [MIN_LENGTH|MAX_LENGTH <n>] …]
  AS <select>;

DROP ROUTE <name>;
```

| Element | Detail |
|---------|--------|
| Method | `GET` `POST` `PUT` `DELETE` `PATCH` `HEAD` |
| Pattern | Absolute path starting with `/` (or relative when using `GROUP`) |
| Path params | `:id` or `{id}` → `$id` |
| Query / body / form / multipart | Same `$name` binding; `$body` for raw payload when declared |
| STATUS | Default 200 |
| REQUIRE | Named scheme from `CREATE AUTH` |
| PARAM | Optional types, defaults, numeric/string constraints, header/cookie sources |
| BODY SCHEMA | Optional JSON Schema string for request body validation |
| BODY TYPE | Native DuckDB STRUCT/LIST/scalar validation and matching OpenAPI schema |
| Handler | Prepared at CREATE; invalid SQL fails CREATE (not first request) |

Routes update **live** while the server is running. Failed replacement leaves
the existing route intact. `BODY SCHEMA` uses the `json_schema` extension from
Query.Farm on DuckDB 2.0; see [request bodies](guide/request-bodies.md) for setup.

### Response modes

| Handler shape | HTTP body |
|---------------|-----------|
| Multiple columns / ordinary names | `application/json` — **array of row objects** |
| `FORMAT ARROW` / Arrow Accept | Arrow IPC stream; BLOB columns are Arrow byte arrays |
| `FORMAT PARQUET` / Parquet Accept | Complete native Parquet file, `application/vnd.apache.parquet` |
| `FORMAT binary` | Exact BLOB body from one row, with optional `content_type` |
| Single column `html` | `text/html; charset=utf-8` |
| Single column `text` | `text/plain; charset=utf-8` |
| Column `location` | sets `Location` (pair with `STATUS 3xx`) |
| Column `set_cookie` / `set-cookie` | sets `Set-Cookie` (stripped from JSON) |

JSON preserves `VARIANT` objects, lists, scalars and nulls as JSON values, but
does not retain DuckDB's full type information. Arrow and Parquet carry native
schema information. JSON rows are encoded once as chunks are fetched; Arrow
converts native chunk vectors without rebuilding each row. Parquet uses native
chunk append and DuckDB 2.0 query submission/completion for `COPY`. These formats
buffer the complete HTTP body and enforce the configured response cap. See
[request budgets](RESOURCE_LIMITS.md) and the
[large-response benchmark](../bench/large_response.sql).

SQL callers use `quackapi_post(..., response_format := 'arrow'|'parquet')` to
decode a binary response directly into `rows LIST<VARIANT>` and
`columns LIST<STRUCT(name VARCHAR, type TYPE)>`. No curl pipe or JSON round trip
is needed. `quackapi_selfdispatch(sql)` produces the same native fields directly
from a fresh connection to the current database. Empty results retain their
column types. The raw HTTP bytes remain available as `body_blob`.

### Error shapes (verified)

| Situation | Status |
|-----------|--------|
| Type / constraint / missing required param | **422** `{"detail":[{loc,msg,type},…]}` |
| Unknown path | **404** |
| Wrong method | **405** + `Allow` |
| Auth failure | **401** |
| Body exceeds effective route/server upload limit (8 MiB default) | **413** |
| Handler internal error | **500** `{"detail":"Internal Server Error"}` (SQL text not leaked) |

---

## Examples

### JSON route

```sql
CREATE ROUTE get_doc GET '/api/documents/:id' AS
SELECT * FROM documents WHERE id = $id::INTEGER;
```

### HTML route

```sql
CREATE ROUTE home GET '/' AS
SELECT '<h1>quackapi</h1>' AS html;

-- With community tera:
-- SELECT tera_render(template, ctx) AS html FROM …;
```

### Static directory + CORS

```sql
SET quackapi_cors_origins = 'https://app.example';
SELECT * FROM quackapi_serve(
  8000,
  host := '0.0.0.0',
  static_dir := './static',
  cors_origins := '*'          -- named param overrides SET
);
```

### Typed params + 422

```sql
CREATE ROUTE search GET '/search'
  PARAM limit INTEGER DEFAULT 10 LE 100
  AS
SELECT id, name FROM users
WHERE name ILIKE $q::VARCHAR || '%'
LIMIT $limit::INTEGER;
```

`limit=101` → 422 `less_than_equal`; `limit=abc` → 422 `type_error` with
`loc=["query","limit"]`.

### POST mutation

```sql
CREATE ROUTE decide POST '/api/suggestions/:id/decision' STATUS 201
  PARAM status VARCHAR
  PARAM actor VARCHAR DEFAULT 'reviewer'
  AS
INSERT INTO decisions BY NAME
SELECT $id::INTEGER AS suggestion_id, $status AS status, $actor AS actor
RETURNING *;
```

```sh
curl -X POST http://127.0.0.1:8000/api/suggestions/1/decision \
  -H 'Content-Type: application/json' \
  -d '{"status":"accepted"}'
```

### Auth

```sql
CREATE AUTH site AS API_KEY;  -- default header X-API-Key
SELECT * FROM quackapi_add_api_key('site', 'super-secret', 'alice');

CREATE ROUTE me GET '/me' REQUIRE site AS
SELECT $claims_sub AS user;
```

```sql
CREATE AUTH jwt_auth AS JWT ( SECRET 'test-secret', ALGORITHM HS256 );
```

### Serve / inspect / stop

```sql
SELECT * FROM quackapi_serve(8000);
SELECT * FROM quackapi_routes();
SELECT * FROM quackapi_servers();
SELECT * FROM quackapi_stop(8000);
```

Built-in (not in `quackapi_routes()`): `/openapi.json`, `/docs`, `/redoc`.

---

## Function table

Surfaces registered by the extension (source: `src/quackapi_extension.cpp` and
related modules). Auto-detection on the community site will list overloads after
`LOAD`; this table is the human guide.

### HTTP lifecycle

| Name | Kind | Purpose |
|------|------|---------|
| `quackapi_serve([port], …)` | table | Start listener (default `127.0.0.1:8000`); resource, upload, cancellation, telemetry and transport options in the [function reference](reference/functions.md) |
| `quackapi_wait(port [, timeout_ms], host := …)` | table | TCP readiness probe → `ready`, `listen_url` |
| `quackapi_stop([port])` | table | Stop one or all servers |
| `quackapi_routes()` | table | Registry: name, method, pattern, status, handler, require_auth, group_name, tags, format, envelope, empty_status, timeout_sec, schedule, max_request_bytes |
| `quackapi_servers()` | table | host, port, listen_url, http_client, http_client_reason |
| `quackapi_requests([port])` | table | Bounded recent request ring |
| `quackapi_telemetry_status([port])` / `quackapi_telemetry_flush([port])` | table | Inspect sinks / synchronously drain pending telemetry |
| `quackapi_cors_origins` | setting | CORS allow-list (`*` or CSV); empty = off |
| `quackapi_compression` / `quackapi_compression_min_bytes` | settings | Response coding (`auto`, `gzip`, `zstd`, `off`) and 1024-byte default threshold |

### Auth

| Name | Kind | Purpose |
|------|------|---------|
| `CREATE` / `DROP AUTH` | DDL | API_KEY, or JWT with a secret (HS256) or a provider's keys (RS256, ES256) |
| `quackapi_add_api_key(auth, key, subject)` | table | Store SHA-256 hash of key |
| `quackapi_auths()` | table | name, kind, header (no secrets) |
| `quackapi_verify_auth(scheme, auth_string)` | scalar | Policy engine probe |

### Groups

| Name | Kind | Purpose |
|------|------|---------|
| `CREATE` / `DROP GROUP` | DDL | Prefix + default auth + OpenAPI tags |
| `quackapi_groups()` | table | name, prefix, require_auth, tags, members |

### Table API

| Name | Kind | Purpose |
|------|------|---------|
| `CREATE API FOR TABLE …` | DDL | Registers GET list + GET by key only |

### Queue

| Name | Kind | Purpose |
|------|------|---------|
| `CREATE` / `DROP QUEUE` | DDL | Register queue options |
| `quackapi_enqueue` | scalar | Enqueue JSON/text payload → job_id |
| `quackapi_dequeue` | table | Claim up to n jobs |
| `quackapi_ack` / `quackapi_nack` | scalar | Complete / retry / dead-letter |
| `quackapi_renew` | scalar | Extend the active delivery-generation lease |
| `quackapi_queues()` | table | depth, in_flight, dead, options |
| `quackapi_jobs` | table (catalog) | Durable job rows |

### Streams & policies

| Name | Kind | Purpose |
|------|------|---------|
| `CREATE` / `DROP STREAM` | DDL | SSE (`GET`) or WebSocket (`WS`) |
| `quackapi_streams()` | table | Inspect streams |
| `CREATE ROW ACCESS POLICY` / `CREATE MASKING POLICY` | DDL | Claims-oriented policies |
| `ALTER TABLE …` policy bind | DDL | Attach/detach |
| `quackapi_policies()` | table | Inspect policies |

### Other

| Name | Kind | Purpose |
|------|------|---------|
| `quackapi_post(url, body[, ct[, headers]], response_format := 'raw', timeout_ms := …)` | scalar/table | Pooled outbound POST; exact `body_blob`; `body` is NULL for invalid UTF-8. `arrow`/`parquet` decode native `rows` and `columns`; raw/default leaves those fields NULL |
| `quackapi_get(url[, headers], response_format := 'raw', timeout_ms := …)` | scalar/table | Pooled outbound GET on the same pool and receipt shape as POST; no body parameter. `arrow`/`parquet` decode native `rows` and `columns` |
| `quackapi_selfdispatch(sql)` | scalar/table | Execute local SQL on a fresh connection; native `rows` and `columns` are captured before JSON serialization |
| `quackapi_http_pool()` | table | Outbound pool per origin: `host, idle, dialed, reused` |
| `quackapi_request(method, path [, body], …)` | table | In-process request → status, BLOB body, content type, headers |
| `quackapi_middlewares()` | table | Inspect SQL middleware definitions |
| `quack_from_routes(framework, path)` / `quack_from_models(framework, path)` | table | AST metadata for fastapi, rails, express and gin; no handler translation |

Internal apply helpers (`quackapi_apply_route`, `quackapi_apply_auth`, …) exist
for the planner and are not part of the public app API.

---

## Platforms & build

| Item | Value |
|------|--------|
| Target DuckDB | **v2.0.0** (CI + submodule pin) |
| Language / build | C++17 / **cmake** |
| Extra toolchains | **None** (no vcpkg, no Rust, no Python at build) |
| Linked deps | DuckDB **bundled httplib** + **mbedtls**, and vendored **nanoarrow IPC** (no separately installed Arrow extension required) |
| Outbound HTTPS | Core `HTTPUtil`; optional `LOAD curl_httpfs` upgrades process-wide client |

| DuckDB arch | Community CI intent |
|-------------|---------------------|
| `linux_amd64`, `linux_arm64` | Build & sign |
| `osx_amd64`, `osx_arm64` | Build & sign |
| `wasm_mvp`, `wasm_eh`, `wasm_threads` | **Excluded** — no server sockets |
| `windows_amd64` | Build & sign |
| `windows_amd64_mingw`, `windows_amd64_rtools`, `windows_arm64` | **Excluded** — not enabled by the repository descriptor |

Repo workflow: `duckdb/extension-ci-tools` pinned to
`fe955ed3a046b0324cac2c691e73d8d776a7d5cc`, `duckdb_version: v2.0.0`,
same `exclude_archs` as `description.yml`.

The repository workflow builds all five target architectures. The pinned upstream
workflow runs runtime tests on Linux AMD64, native macOS ARM64 and Windows AMD64;
Linux ARM64 and macOS AMD64 distribution jobs build without runtime tests. The
separate Linux AMD64 integration job exercises PostgreSQL, native byte budgets,
cancellation, WebSockets and real HTTP contracts. Community publication separately
requires an accepted descriptor update and successful signing; a repository CI
result alone does not update the hosted package.

---

## Honest limits

1. **Single-writer OLTP** — DuckDB file locking; suitable for small concurrent
   reviewer sets, not high-write multi-tenant SaaS.
2. **Instance-scoped registry** — routes/auth/groups/streams/queue *options*
   die with the process; re-run DDL on boot. Job **rows** in `quackapi_jobs`
   persist.
3. **Serve memory limit** — `quackapi_serve` leaves DuckDB's `memory_limit`
   alone; cap it with `memory_limit := '512MB'` or `SET quackapi_memory_limit`.
4. **Body size** — 8 MiB default. Server `max_request_bytes` is the hard ceiling
   (maximum 1 GiB); route `WITH (max_request_bytes = …)` opts into a larger upload
   within it. Raising only the server ceiling leaves routes at 8 MiB.
5. **JWT** — checks tokens; the browser redirect to a provider's login page is not built in.
6. **Table API** — read-only GET scaffold.
7. **WebSockets are streams only** (`CREATE STREAM … WS`). `REQUIRE`, `GROUP` and middleware work on them.
8. **Cancellation** — `cancel_on_disconnect := true` interrupts route SQL and
   blocked plain-HTTP POSTs. HTTPS abort support is backend-limited. Upstream
   jobs need their own cancellation APIs; POST does not relay token streams.

---

## Related links

- Source: [github.com/asubbarao/quackapi](https://github.com/asubbarao/quackapi)
- FastAPI parity scorecard: [`docs/FASTAPI_PARITY.md`](FASTAPI_PARITY.md)
- Queue semantics: [`docs/QUEUE.md`](QUEUE.md)
- Outbound HTTP: [`docs/curl_httpfs.md`](curl_httpfs.md)
- Submission YAML: [`description.yml`](../description.yml)
