# Extension composition — handlers are SQL

**The whole product idea:** `CREATE ROUTE` / `CREATE STREAM` handlers are ordinary SQL.
Whatever you can `LOAD` and call from a `SELECT`, a request can call.

No C++ rewrite per companion. No second process for “the PDF service.” Same DuckDB session,
same address space, same type system.

```text
browser  ──►  quackapi (SQL handlers + GraphQL)
                    │
                    ├── local tables / views
                    ├── CREATE ROUTE / API FOR TABLE   (REST → your SQL)
                    ├── POST /graphql | GRAPHQL ROUTE  (GQL → SELECT …)
                    ├── curl_httpfs / httpfs  (read_text, read_json, …)
                    ├── http_client           (http_get, http_post, …)
                    ├── sitting_duck          (AST / quack_from_*; optional GQL parse recipe)
                    ├── quack                 (quack_query / ATTACH)
                    └── pdf / tera / …        (community companions)
```

**Dual surface:** GraphQL + ordinary HTTP on the same session — both resolve to SQL ([GraphQL](graphql.md)). Companions run *inside* handlers; they are not a second API product.

Every statement and function is in the [DDL reference](../reference/ddl.md) and
[function reference](../reference/functions.md). This page is **recipes only**.

---

## Recipe 1 — Outbound gateway

Join remote HTTP with local tables inside one route. Prefer DuckDB’s shared
HTTP stack so `quackapi_serve` batteries (`curl_httpfs` when available) speed
you up for free — see [curl_httpfs](../curl_httpfs.md).

### GET proxy via `read_text` / httpfs

```sql
LOAD httpfs;        -- or curl_httpfs
LOAD quackapi;

CREATE OR REPLACE ROUTE proxy GET '/proxy/{file:path}'
  PARAM file VARCHAR PATTERN '^[A-Za-z0-9_-][A-Za-z0-9_./-]*$' AS
SELECT
  $file AS requested_file,
  content AS body,
  length(content) AS bytes
FROM read_text('https://raw.githubusercontent.com/' || $file);

CREATE OR REPLACE ROUTE http_util GET '/http_util' AS
SELECT curl_httpfs_http_util_name() AS http_util;

SELECT * FROM quackapi_serve(18080);
```

Write the host into the SQL, as here. `read_text($url)` with an address from the request would also read the
server's own files, such as `.env`, and addresses inside your network.

```sh
curl -sS "http://127.0.0.1:18080/http_util"
# [{"http_util":"MultiCurl"}]   # when curl_httpfs is active
```

[`examples/proxy_curl_httpfs.sql`](../../examples/proxy_curl_httpfs.sql) is this as a file to run.

`quackapi_fetch`, `quackapi_get` and `quackapi_post` [call other services](call-other-services.md) and reuse connections. For remote data
files, DuckDB's `read_json`, `read_csv`, and `read_parquet` are alternatives
that parse the data directly. For general HTTP calls, community extensions
`http_client` and `http_request` are separate alternatives; `http_request`
documents concurrent requests within a chunk. They expose overlapping function
names, so choose the extension that fits your application.

For a binary file response, use DuckDB 2.0's `read_blob` and quackapi's
`FORMAT binary` route. This reads bytes without converting them to UTF-8:

```sql
CREATE ROUTE logo GET '/logo' FORMAT binary AS
SELECT content AS body, 'image/png' AS content_type
FROM read_blob('/srv/www/logo.png');
```

When the upstream response status or headers are needed, `quackapi_get` returns
them with the exact bytes in `body_blob`. `read_blob(url)` is the simpler path
when only bytes are needed.

For an outbound POST, both scalar receipts and the table form include
`body_blob`, preserving bytes even when they are not valid UTF-8. The text
`body` field is `NULL` for invalid UTF-8 and otherwise remains available:

```sql
-- Scalar receipt
SELECT (quackapi_post('https://api.example.com/jobs', $body::VARCHAR,
                      timeout_ms := 120000)).body_blob;

-- Table form, which also yields the receipt as columns
SELECT status, body_blob
FROM quackapi_post('https://api.example.com/jobs', '{"run":true}',
                   content_type := 'application/json', timeout_ms := 120000);
```

`timeout_ms` is a positive, keyword-only per-call cap and overrides
`quackapi_http_timeout_ms` for that call. The caller's query deadline or a
served route's `query_timeout_ms` remains an outer cap and wins if shorter.

### Typed Arrow and Parquet replies

Select a typed response directly on `quackapi_post` instead of reparsing JSON or
passing a curl pipe to a reader. Both scalar and table forms decode the returned
binary bytes natively:

```sql
-- Assumes an exec route at /sql on the selected QuackAPI service.
SELECT receipt.rows[1].amount AS amount, receipt.columns
FROM (
  SELECT quackapi_post('http://127.0.0.1:8000/sql',
                      '{"sql":"SELECT 12345678901234567890.1234::DECIMAL(24,4) AS amount"}',
                      response_format := 'arrow') AS receipt
);
```

Use `response_format := 'parquet'` for a Parquet reply. `rows` is a
`LIST<VARIANT>` whose values retain native type tags; `columns` is a
`LIST<STRUCT(name VARCHAR, type TYPE)>` and retains schema even for empty or
all-null results. The raw bytes remain in `body_blob`. Raw/default responses
and failed decoding leave the typed fields NULL; decode errors are recorded in
`error` while preserving the original status and bytes.

When the SQL targets the same database, `quackapi_selfdispatch(sql)` produces
these native fields directly before JSON serialization, using a fresh local
connection and the caller's privileges. It does not apply route authentication
or middleware. JSON text in `body` remains available for callers that need it.
See [request budgets](../RESOURCE_LIMITS.md) for buffering and temporary-storage
limits and the [function reference](../reference/functions.md#outbound-calls-and-local-execution)
for receipt and timeout details.

### POST with headers

```sql
CREATE ROUTE score POST '/score' ENVELOPE object AS
SELECT quackapi_post('https://api.partner.com/v1/score', $body, 'application/json',
                     MAP {'Authorization': 'Bearer ' || getenv('PARTNER_TOKEN')}).body::JSON AS answer;
```

With the community extension `http_client` the call is
`http_post('https://…', MAP {'Authorization': …, 'Content-Type': 'application/json'}, $body::JSON)`, whose `status` and
`body` are fields of the answer. `getenv` is a function of the DuckDB shell.

### An address or a file name from a table

`quackapi_get` takes a column, so it can be called for each row:

```sql
CREATE TABLE orders (id INTEGER, partner_url VARCHAR);

CREATE ROUTE enrich GET '/orders/:id' AS
SELECT o.*, quackapi_get(o.partner_url).body AS partner_says
FROM orders o
WHERE o.id = $id::INTEGER;
```

`read_text`, `read_csv` and most other functions that open files do not: DuckDB wants to know the name before the query
starts. Put the statement together and run it with
[`quackapi_selfdispatch`](sql-over-http.md#quackapi_selfdispatchsql-the-exec-route-without-http), with every quote in the
name doubled:

```sql
CREATE TABLE documents (id INTEGER, path VARCHAR);

CREATE ROUTE document_text GET '/documents/:id/text' ENVELOPE object EMPTY STATUS 404 AS
SELECT quackapi_selfdispatch('SELECT content FROM read_text(''' || replace(path, '''', '''''') || ''')').body::JSON AS rows
FROM documents WHERE id = $id::INTEGER;
-- {"rows":[{"content":"…"}]}
```

---

### Programs on this machine

`quackapi_run(['wc', '-l', '--', $file])` starts a program without a shell, stops it with its request, and returns its
exit code and output: [running programs](run-programs.md). The community extension `shellfs` runs a shell command as if
it were a file. Use it for commands that you write yourself. With a value from a request in the command, a caller can
run anything on your server.

---

## Recipe 2 — SSE live (honest transport)

Push rows as Server-Sent Events. Full guide: [CREATE STREAM](stream.md).

```sql
LOAD quackapi;

CREATE STREAM ticks GET '/ticks' AS
SELECT i AS id, 'tick' AS msg FROM range(3) t(i);

-- long-lived poll
CREATE OR REPLACE STREAM live GET '/live' WITH (interval='1s') AS
SELECT now() AS ts;

SELECT * FROM quackapi_serve(8000);
```

```sh
curl -N http://127.0.0.1:8000/ticks
# Content-Type: text/event-stream
# id: 0
# data: {"id":0,"msg":"tick"}
```

**Honest limits (do not plan around these):**

| Want | Reality |
|------|---------|
| Browser `EventSource` / SSE | **Yes** — `CREATE STREAM … GET` |
| WebSocket Upgrade | **Yes** — `CREATE STREAM … WS` |
| Streams in `quackapi_routes()` | **No** — use `quackapi_streams()` (`transport` is `'sse'` or `'ws'`) |
| `REQUIRE` auth on streams | **Yes** — see [streams](stream.md#who-may-open-a-stream) |

A bus extension (e.g. community pub/sub) can feed the `SELECT` behind the stream
when LOADed; quackapi only owns the SSE wire format.

---

## Recipe 3 — `sitting_duck` / `quack_from_x`

Point at an existing app tree; get **route + model IR rows**. Native table functions
ship in quackapi and **auto-INSTALL/LOAD `sitting_duck` FROM community** on first use.

```sql
LOAD quackapi;

-- Routes: method, path, handler_name, file, …
SELECT method, path, handler_name
FROM quack_from_routes('fastapi', 'bridges/from_x/fixtures/fastapi_mini')
ORDER BY method, path;
-- GET  /articles/{slug}  get_article
-- POST /login            login

-- Models → field IR (then BODY SCHEMA by hand or generator)
SELECT model_name, field_name, field_type, is_required
FROM quack_from_models('fastapi', 'bridges/from_x/fixtures/fastapi_mini');
```

Both functions accept `fastapi`, `rails`, `express`, or `gin` as the framework.

**What is automatic vs not:**

| Automatic | Escape hatch |
|-----------|----------------|
| Decorators / DSL → route IR | Imperative handler bodies (never transpiled) |
| Pydantic / validates / tags → field IR | Rewrite body as SQL, macro, or [queue](queue.md) worker |
| Review IR → write `CREATE ROUTE` | Keep a thin external service and call it (recipe 1) |

More narrative, corpus numbers, and migration tips: [Coming from FastAPI](../from-fastapi.md).
Bridge layout and tests: [`bridges/from_x/`](../../bridges/from_x/README.md).

---

## Recipe 4 — Quack mesh

**Composition, not a second server inside quackapi.** When DuckDB's **`quack`**
extension is LOADed, a handler can fan out to another DuckDB process over the
quack remote protocol — same pattern as any other TVF.

```sql
LOAD quack;      -- separate extension; not bundled into quackapi
LOAD quackapi;

-- On the other machine: FROM quack_serve('quack:localhost:9494', token := 'your-token');

CREATE ROUTE edge_health GET '/mesh/health' AS
SELECT *
FROM quack_query(
  'quack:localhost:9494',
  'SELECT 1 AS ok',
  token := 'your-token'
);

CREATE ROUTE edge_table GET '/mesh/items' AS
SELECT *
FROM quack_query(
  'quack:localhost:9494',
  'SELECT * FROM items LIMIT 100',
  token := 'your-token'
);
```

REST auth can be inspected through `quackapi_verify_auth`. This does not
configure authentication for the separate core Quack RPC server:

```sql
SELECT (quackapi_verify_auth('site', 'k-secret')).ok;
```

The same extension also lets you [send SQL to a server that holds its shell](operating.md).

Quack RPC uses DuckDB's `quack_authentication_function` and
`quack_authorization_function` settings. Configure those core hooks explicitly
when needed; `CREATE AUTH` and `quackapi_serve` do not modify them.

quackapi still only listens with `quackapi_serve`. Mesh nodes are whatever quack
servers you already run.

---

## Recipe 5 — PDF companion (one process)

Closure-style PDF review is **one DuckDB process** — routes +
community `pdf` + optional `tera` + tables. Function names come from the **`pdf`**
extension you load (not from quackapi).

```sql
INSTALL pdf FROM community;
LOAD pdf;
LOAD quackapi;

-- Typical community surfaces (names as used in product docs):
--   read_pdf_words, pdf_redact, …
-- Confirm against the pdf extension README for your DuckDB version.

-- A table function gets the file's name as text: see "An address or a file name from a table" above.
CREATE ROUTE doc_words GET '/docs/:id/words' ENVELOPE object EMPTY STATUS 404 AS
SELECT quackapi_selfdispatch('FROM read_pdf_words(''' || replace(path, '''', '''''') || ''')').body::JSON AS words
FROM documents WHERE id = $id::INTEGER;

SELECT * FROM quackapi_serve(8000, memory_limit := '4GB');  -- headroom for PDF work
```

For pages around it, see [HTML pages](html-pages.md). Calling the “PDF service” is a function call in the same address space — not an RPC.

---

## Non-goals (explicit)

These are **out of scope** for quackapi composition stories and this guide:

| Non-goal | Why |
|----------|-----|
| Asio / custom async server rewrite | Inbound remains httplib |
| `WITH HISTORY` / time-travel as a product feature | Ordinary DuckDB time-travel if *you* enable it; not a quackapi API |

---

## Next

1. [Routes & params](routes-and-params.md) — muscle memory for `$name::TYPE`
2. [SSE streams](stream.md) — full `CREATE STREAM` grammar
3. [Outbound curl_httpfs](../curl_httpfs.md) — client selection + `/healthz`
4. [from-fastapi](../from-fastapi.md) — migration narrative
5. [Function reference](../reference/functions.md) — every `quackapi_*`
