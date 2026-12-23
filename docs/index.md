# quackapi

**A FastAPI-class web framework that lives inside DuckDB.**

You write routes. The database is the type system, the request validator, and the response encoder. One process serves HTTP and runs SQL.

```
browser  ──►  DuckDB [ quackapi ]
```

If you already know “routes,” you know enough to start.

This guide follows the current source checkout. Community packages follow the
separate [registry pin](https://github.com/duckdb/community-extensions/blob/main/extensions/quackapi/description.yml).
Read the [migration notes](MIGRATION.md) when upgrading existing applications.

DuckDB 2.0 native values carry route metadata and response data: numeric
parameter limits retain their precision, JSON preserves VARIANT value kinds,
and Arrow converts result batches directly. JSON does not carry the full DuckDB
type system. `quackapi_selfdispatch(sql)` returns native rows directly;
`quackapi_post(..., response_format := 'arrow'|'parquet')` decodes typed HTTP
replies into native VARIANT rows and logical TYPE metadata. See
[typed replies](guide/extension-composition.md#typed-arrow-and-parquet-replies)
and [VARIANT inputs](guide/request-bodies.md#flexible-fields-with-variant).
Parquet output uses DuckDB 2.0 submitted COPY. Large responses still buffer their HTTP body;
see [response budgets](RESOURCE_LIMITS.md) and the
[JSON/Arrow benchmark](../bench/large_response.sql).

---

## Five-line hello world

Build (once):

```sh
git clone --recurse-submodules https://github.com/asubbarao/quackapi
cd quackapi
GEN=ninja make release
./build/release/duckdb -unsigned
```

In the DuckDB shell:

```sql
LOAD 'build/release/extension/quackapi/quackapi.duckdb_extension';

CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item  GET '/items/:id' AS SELECT $id::INTEGER AS id;

SELECT * FROM quackapi_serve(8000);
```

In another terminal (outputs below are from a live run against `build/release/duckdb -unsigned`):

```sh
curl http://127.0.0.1:8000/hello
# [{"msg":"world"}]

curl http://127.0.0.1:8000/items/42
# [{"id":42}]

curl http://127.0.0.1:8000/items/abc
# {"detail":[{"loc":["path","id"],"msg":"Input should be a valid integer","type":"type_error"}]}
# HTTP 422
```

That is the whole product idea:

1. **`CREATE ROUTE`** registers an HTTP endpoint whose handler is SQL.
2. **`$id::INTEGER`** (and friends) type-check request values.
3. Failures return **FastAPI-shaped 422** JSON: `{ "detail": [ { "loc", "msg", "type" } ] }`.
4. Success returns a **JSON array of row objects** by default — your `SELECT` list *is* the response model.

> **Parser tip:** run `LOAD quackapi;` first in a sequential session (interactive shell or FIFO stdin). Putting `LOAD` and `CREATE ROUTE` in one `duckdb -c "…"` string can parse the route before the extension is loaded.

---

## You write routes. Everything else is included.

| You need | You write | Built-in |
|----------|-----------|----------|
| HTTP methods | `GET` / `POST` / `PUT` / `PATCH` / `DELETE` / `HEAD` | 405 + `Allow`, auto-HEAD for GET |
| Path / query params | `$name::TYPE` or `PARAM name TYPE …` | 422 validation |
| JSON / form / multipart bodies | same `$name` namespace | body binder |
| Auth | `CREATE AUTH` + `REQUIRE` | API key; JWT HS256, or RS256 / ES256 from an identity provider |
| Instant list/get CRUD | `CREATE API FOR TABLE` | expands to two GET routes |
| Versioned prefix + shared auth | `CREATE GROUP` | APIRouter-style |
| Background jobs | `CREATE QUEUE` + enqueue/dequeue/ack | durable `quackapi_jobs` table |
| Live push | `CREATE STREAM … GET` | Server-Sent Events |
| Row security | `CREATE ROW ACCESS POLICY` | claims-keyed filters |
| Column redaction | `CREATE MASKING POLICY` | claims-keyed masks |
| Static files | `static_dir := '…'` on serve | unrouted GETs |
| OpenAPI | open the browser | `/openapi.json`, `/docs`, `/redoc` |
| Thin GraphQL (v0) + dual surface | REST + GraphQL both → SQL; `FOR TABLE` + `GRAPHQL ROUTE` | [graphql-v0.md](guide/graphql-v0.md) |

Start the server with:

```sql
SELECT * FROM quackapi_serve(8000);
-- → http://127.0.0.1:8000
```

Stop with:

```sql
SELECT * FROM quackapi_stop();
-- or SELECT * FROM quackapi_stop(8000);
```

---

## Mental model (one page)

### Request → bind → SQL → response

1. HTTP request hits a registered pattern (`/items/:id`).
2. Path, query, header, cookie, and body values land in the same **`$name`** parameter namespace.
3. Handler SQL runs with those parameters prepared.
4. Result rows become JSON (or `html` / `text` / redirect / Set-Cookie — see [headers, cookies, redirects](guide/headers-cookies-redirects.md)).

### Response envelope

| Handler shape | Response |
|---------------|----------|
| Multiple columns (default) | `application/json` **array of objects** |
| `ENVELOPE object` (FORMAT json) | bare **JSON object** (exactly one row); 0 rows → `null` unless `EMPTY STATUS` |
| `EMPTY STATUS <n> [BODY '…']` | 0-row result → that status (default body `{"detail":"Not Found"}`) |
| Single column named `html` | `text/html; charset=utf-8` raw body |
| Single column named `text` | `text/plain; charset=utf-8` raw body |
| Column `location` (+ `STATUS 3xx`) | redirect (`Location` header) |
| Column `set_cookie` / `set-cookie` | `Set-Cookie` header (stripped from JSON) |

Example of typed JSON (bool / number / null preserved):

```sql
CREATE ROUTE page_json GET '/json' AS
SELECT 'world' AS msg, 42 AS n, true AS ok, NULL::INTEGER AS missing;
```

```sh
curl http://127.0.0.1:8000/json
# [{"msg":"world","n":42,"ok":true,"missing":null}]
```

Single-row object (opt-in; array remains the default):

```sql
CREATE ROUTE health GET '/api/health' ENVELOPE object AS
SELECT 'ok' AS status;
-- → {"status":"ok"}
```

### Live registry

Routes created **after** serve is already running are live immediately. Inspect them:

```sql
SELECT name, method, pattern, status, require_auth
FROM quackapi_routes();
```

Handler SQL is validated at `CREATE` time. Broken SQL fails at create — not on first request.

---

## Guided tour (read top to bottom)

### Task guides

1. [Routes, typed params, and 422](guide/routes-and-params.md)  
2. [Request bodies (JSON, form, multipart, BODY SCHEMA)](guide/request-bodies.md)  
3. [Headers, cookies, redirects, status codes, content types](guide/headers-cookies-redirects.md)  
4. [Auth (API key + JWT) and REQUIRE](guide/auth.md)  
5. [CREATE API FOR TABLE (instant CRUD reads)](guide/table-api.md)  
6. [CREATE GROUP (prefix + shared auth = versioning)](guide/groups.md)  
7. [CREATE QUEUE (background jobs + worker)](guide/queue.md)  
8. [CREATE STREAM (SSE)](guide/stream.md)  
9. [Extension composition (fetch, SSE, from_x, mesh, PDF)](guide/extension-composition.md)  
10. [Row access & masking policies](guide/policies.md)  
11. [Static files (`static_dir`)](guide/static-files.md)  
12. [OpenAPI, Swagger UI, ReDoc](guide/openapi.md)  
13. [Thin GraphQL v0 (catalog tables)](guide/graphql-v0.md)
14. [Response compression](guide/compression.md)
15. [SQL middleware](MIDDLEWARE.md)
16. [Running the server fast (allocator setting)](guide/performance.md)

### Reference

- [DDL grammar (every CREATE noun)](reference/ddl.md)  
- [SQL functions (`quackapi_*`)](reference/functions.md)

### FastAPI readers

- [FastAPI conformance map](fastapi-parity.md)
- [Framework route/model metadata import](from-fastapi.md)
- [Migration notes](MIGRATION.md)

### Feature ledger

Authoritative built-vs-not list: [FEATURE_STATUS.md](FEATURE_STATUS.md).

---

## Install & load

### From source (today)

```sh
GEN=ninja make release
./build/release/duckdb -unsigned
```

```sql
LOAD quackapi;
-- or absolute path:
-- LOAD '/path/to/build/release/extension/quackapi/quackapi.duckdb_extension';
```

### Community

```sql
INSTALL quackapi FROM community;
LOAD quackapi;
```

**Target DuckDB:** v2.0.0. Platforms: Linux/macOS amd64+arm64 and Windows
amd64. wasm, Windows MinGW/rtools, and Windows arm64 are excluded.

---

## Honest limits (so you plan correctly)

- **Single-writer DuckDB** — fine for many concurrent readers and light writes; not a pooled OLTP app tier.
- **JWT** — checks tokens (HS256, RS256, ES256); it does not run the browser redirect to a provider's login page.
- **`CREATE API FOR TABLE`** — read routes only (list + get by key).
- **WebSocket** — a stream, not a route: [`CREATE STREAM … WS`](guide/stream.md#websocket).
- **Response gzip / zstd** — [compression guide](guide/compression.md).
- Registry (routes, auth, groups, queues, streams) lives on the **database instance**. Re-run DDL after reopen. Queue **jobs** (`quackapi_jobs`) are normal tables and survive restart.

---

## Next step

Open [Routes, typed params, and 422](guide/routes-and-params.md) and run every `curl` against your own `quackapi_serve` process.
