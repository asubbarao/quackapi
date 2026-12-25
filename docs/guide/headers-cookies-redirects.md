# Headers, cookies, redirects, status codes, content types

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## X-Request-ID and `$request_id`

Every response gets an `X-Request-ID` header. Handlers can read it as `$request_id`
(no `PARAM` declaration needed — the server always binds it).

| Inbound | Behavior |
|---------|----------|
| `X-Request-ID` / `X-Request-Id` (printable ASCII) | Echoed on the response; bound as `$request_id` |
| Missing, empty, or control-only | Server mints a uuidv7 |
| Longer than 128 chars | Truncated to 128 printable ASCII (controls stripped) |

```sql
CREATE ROUTE echo_rid GET '/echo-rid' AS
  SELECT $request_id::VARCHAR AS id;
```

```sh
curl -i http://127.0.0.1:8000/echo-rid
# HTTP 200
# X-Request-ID: <uuidv7>
# [{"id":"<same uuidv7>"}]

curl -i http://127.0.0.1:8000/echo-rid -H 'X-Request-ID: client-rid-deadbeef'
# HTTP 200
# X-Request-ID: client-rid-deadbeef
# [{"id":"client-rid-deadbeef"}]
```

Structured access log lines (when `access_log:=true`, the default) include
`request_id` on stderr as JSON (`"type":"access",…`).

### Table-backed access logs

`access_log` also accepts `false` to disable logging or a table name to append
one row per request to an operator-created table. The table writer recognizes
these columns by name: `request_id`, `received_at`, `method`, `path`,
`route_name`, `status`, `duration_ms`, `bytes_out`, `client_ip`, and
`user_agent`. Other columns are left to their defaults. `route_name` is NULL
for a 404 and `static` for a response served by `static_dir`.

```sql
CREATE TABLE http_access_log (
  request_id VARCHAR,
  received_at TIMESTAMP,
  method VARCHAR,
  path VARCHAR,
  route_name VARCHAR,
  status INTEGER,
  duration_ms DOUBLE,
  bytes_out BIGINT,
  client_ip VARCHAR,
  user_agent VARCHAR,
  operator_note VARCHAR DEFAULT 'keep'
);

SELECT * FROM quackapi_serve(8000, access_log := 'http_access_log');
```

Appends are batched at 100 rows or one second. The pending queue is capped at
10,000 entries; overflow is written to stderr and counted in `/healthz` as
`access_log_overflow_count`. A missing or broken table never changes the
response: quackapi emits one warning for the failure episode, falls back to
the stderr JSON log, and retries with backoff from one second to 60 seconds. A
successful retry emits a recovery line and resumes table logging. The in-process
test client accepts the same option, for example
`quackapi_request('GET', '/health', access_log := 'http_access_log')`.

---

## Header parameters

Declare a header with `PARAM … HEADER`. Underscores in the SQL name become hyphens on the wire (`x_token` → `X-Token`). Lookup is case-insensitive.

```sql
CREATE ROUTE header_echo GET '/header-echo'
  PARAM x_token HEADER
  AS
SELECT $x_token::VARCHAR AS token;
```

```sh
curl http://127.0.0.1:8000/header-echo -H 'X-Token: abc'
# [{"token":"abc"}]

curl http://127.0.0.1:8000/header-echo -H 'x-token: lower'
# [{"token":"lower"}]

curl http://127.0.0.1:8000/header-echo
# {"detail":[{"loc":["header","x_token"], … "type":"missing" …}]}
# HTTP 422
```

A header that may come more than once is a list: `PARAM x_tag VARCHAR[] HEADER`.

### Explicit wire name

```sql
CREATE ROUTE ua GET '/ua'
  PARAM agent VARCHAR HEADER 'User-Agent'
  AS
SELECT $agent::VARCHAR AS agent;
```

```sh
curl http://127.0.0.1:8000/ua -H 'User-Agent: quackapi-test/1.0'
# agent contains quackapi-test/1.0
```

---

## Cookie parameters

```sql
CREATE ROUTE profile GET '/profile'
  PARAM session COOKIE
  AS
SELECT $session::VARCHAR AS session;
```

```sh
curl http://127.0.0.1:8000/profile -H 'Cookie: session=sess-abc'
# [{"session":"sess-abc"}]

curl http://127.0.0.1:8000/profile -H 'Cookie: other=1; session=xyz; flag=true'
# [{"session":"xyz"}]

curl http://127.0.0.1:8000/profile
# loc=["cookie","session"] — HTTP 422
```

---

## Set-Cookie on the response

Project a column named `set_cookie` (or `set-cookie`). It becomes a `Set-Cookie` header and is **removed** from the JSON body.

```sql
CREATE ROUTE login POST '/login' AS
SELECT 'session=sess-abc; Path=/; HttpOnly; Secure; SameSite=Lax' AS set_cookie, true AS ok;
```

```sh
curl -i -X POST http://127.0.0.1:8000/login \
  -H 'Content-Type: application/json' -d '{}'
# HTTP 200
# Set-Cookie: session=sess-abc; Path=/; HttpOnly; Secure; SameSite=Lax
# [{"ok":true}]
```

A cookie that signs somebody in needs those attributes, and a value that nobody can guess: see
[your own sessions](auth.md#your-own-sessions).

A list sends one cookie for each element:

```sql
CREATE ROUTE login_twice POST '/login-twice' ENVELOPE object AS
SELECT ['access=a; HttpOnly', 'refresh=r; HttpOnly; Path=/refresh'] AS set_cookie, true AS ok;
```

---

## Redirects

Use `STATUS` in the 3xx range and a `location` column:

```sql
CREATE ROUTE old_home GET '/old-home' STATUS 307 AS
SELECT '/new-home' AS location;
```

```sh
curl -i http://127.0.0.1:8000/old-home
# HTTP 307
# Location: /new-home
# (empty body when location is the only control column)
```

Spaces and text outside ASCII are percent-encoded, so `'/café'` is sent as `/caf%C3%A9`. A `%` stays as it is, so encode
what a user typed yourself: `'/search?q=' || url_encode($q)`.

Extra data columns still appear in the body; `location` is stripped:

```sql
CREATE ROUTE moved GET '/moved' STATUS 301 AS
SELECT 'https://example.com/new' AS location, 'gone' AS note;
```

```sh
curl -i http://127.0.0.1:8000/moved
# HTTP 301
# Location: https://example.com/new
# [{"note":"gone"}]
```

`$query_string` is the query as the client wrote it, without the `?`, and empty when there is none. A route that moved
passes it on:

```sql
CREATE ROUTE genres GET '/v1/genres' STATUS 308 AS
SELECT concat_ws('?', '/v1/styles', nullif($query_string, '')) AS location;
```

```sh
curl -i 'http://127.0.0.1:8000/v1/genres?limit=5&sort=name'
# Location: /v1/styles?limit=5&sort=name
```

A route with a `PARAM query_string` of its own gets that one instead.

---

## Status codes

```sql
CREATE ROUTE status_created GET '/status/created' STATUS 201 AS
SELECT 'created' AS text;

CREATE ROUTE status_teapot GET '/status/teapot' STATUS 418 AS
SELECT 'short' AS text;

CREATE ROUTE status_nocontent GET '/status/nocontent' STATUS 204 AS
SELECT '' AS text;
```

Valid range for `STATUS` is **200–599**. Default is **200**.

---

A column can set the status per answer. These columns set the answer and are left out of its body:

| Column | Sets |
|---|---|
| `location` | the `Location` header |
| `set_cookie` | a cookie, or a list of them. Those of all rows and columns of this name add up |
| `response_status` | the status, instead of the route's `STATUS` |
| `response_headers` | more headers, from a `MAP` or `STRUCT` of names and values. A list as the value sends the header several times |

```sql
CREATE ROUTE put_item PUT '/items/:id' ENVELOPE object AS
SELECT $id::INTEGER AS id,
       CASE WHEN $id::INTEGER > 100 THEN 201 ELSE 200 END AS response_status,
       {'X-Store': 'main'} AS response_headers;
```

The first row decides, apart from cookies, which add up. A header with a line break in it, or one that the server
sets itself such as `Content-Length`, is refused.

---

## Errors from a handler

`quackapi_error(status, detail [, headers])` ends the request with that answer when the query reaches it.
The status is 400 to 599. `detail` is text or any other value, such as a `STRUCT`, which becomes JSON.

```sql
CREATE TABLE accounts (id INTEGER PRIMARY KEY, owner VARCHAR NOT NULL, email VARCHAR UNIQUE, balance INTEGER);
INSERT INTO accounts VALUES (1, 'ann', 'ann@example.com', 50);

CREATE ROUTE withdraw GET '/withdraw/:amount' ENVELOPE object AS
SELECT CASE WHEN balance >= $amount::INTEGER THEN balance - $amount::INTEGER
            ELSE quackapi_error(409, 'Only ' || balance || ' left') END AS balance
FROM accounts WHERE id = 1;
```

```sh
curl http://127.0.0.1:8000/withdraw/80
# {"detail":"Only 50 left"}
# HTTP 409
```

It works in middleware too. The change the request was making is rolled back.

### An error means nothing was changed

A handler that writes is committed only once its answer is made. So a write is undone as well when the answer cannot be
sent: it is over `max_response_bytes` (507), takes longer than the query timeout (504), has a `response_status` or header
that is not allowed, or does not fit `ENVELOPE object`, `FORMAT binary` or `RETURNS` (500). A client that gets a 5xx can
try again without writing twice. A `response_status` of 400 or more that the handler chose itself keeps its change.

The change is already made, and stays, when something fails

- after the handler: an `AFTER` middleware that fails, or an [MCP tool](mcp-tools.md)'s answer that is too large only
  with what MCP adds around it;
- in a [streamed answer](stream.md) (`stream := true`), whose status is sent before the last row;
- in a handler that is one `postgres_query` call, which Postgres commits by itself, or in work that a function does on a
  connection of its own, such as `quackapi_enqueue`, `quackapi_send_webhook` and `quackapi_post`;
- in [SQL that the request brings](sql-over-http.md), unless it has its own `BEGIN`.

A write that breaks a table's own rules answers without any of this:

| The table says | Answer |
|---|---|
| `PRIMARY KEY`, `UNIQUE`, `REFERENCES` | **409**, also for [`UPDATE … RETURNING`](routes-and-params.md#when-requests-write-at-the-same-time) of a row that another table refers to |
| `NOT NULL` | **422** `not_null` at `["body","<column>"]` |
| `CHECK` | **422** `value_error` at `["body"]` |

### Check something first

DuckDB skips the parts of a query that cannot change its rows, and a check can be such a part: in a CTE or a join, when
the other side has no rows or nothing uses the column. The answer is then 200 with no rows. So do not join a check to
the data. Give it a statement of its own, which always runs before the next one:

```sql
CREATE TABLE rooms (id INTEGER, private BOOLEAN);
CREATE TABLE notes (room INTEGER, txt VARCHAR);
INSERT INTO rooms VALUES (1, false), (2, true);

CREATE ROUTE room_notes GET '/rooms/:room/notes' AS $$
  LET allowed AS SELECT CASE WHEN EXISTS (FROM rooms WHERE id = $room::INTEGER AND NOT private)
                             THEN true ELSE quackapi_error(404, 'No such room') END;
  SELECT txt FROM notes WHERE room = $room::INTEGER;
$$;
```

For a check that several routes share, and for a stream or a route with `PAGINATE`, which take one `SELECT`, use
[`BEFORE` middleware](../MIDDLEWARE.md). It always runs first as well.

### Errors as problem+json

FastAPI's `{"detail": …}` is the default. For the standard form of [RFC 9457](https://www.rfc-editor.org/rfc/rfc9457),
which .NET, Spring and many API gateways use:

```sql
SET GLOBAL quackapi_error_format = 'problem';
```

```sh
curl http://127.0.0.1:8000/withdraw/80
# Content-Type: application/problem+json
# {"type":"about:blank","title":"Conflict","status":409,"detail":"Only 50 left","instance":"/withdraw/80"}
```

A 422 lists its mistakes under `errors`, in the same form as FastAPI's `detail`. `quackapi_error` with a `STRUCT` can
set `type`, `title` and fields of your own. The setting applies to servers that start after it;
`error_format := 'problem'` in `quackapi_serve` does the same for one server. The API description changes with it.

---

## Your own error pages

`CREATE ERROR HANDLER` replaces the body of failed requests, also those that no route ever saw, such as a body
that is too large (413):

```sql
CREATE ERROR HANDLER FOR 404 AS
SELECT '<h1>There is no such page</h1>' AS html WHERE $accept LIKE '%text/html%';

CREATE ERROR HANDLER FOR 5XX AS
SELECT 'Something broke. Quote ' || $request_id || ' when you ask us.' AS detail;
```

- `FOR` takes one status from 400 to 599, `4XX`, `5XX` or `ANY`. The closest one is used.
- It is one `SELECT`. It reads `$status`, `$detail`, `$method`, `$path`, `$route`, `$request_id` and `$accept`.
- A column `html` or `text` is the whole answer; otherwise the columns become one JSON object. `response_status` and
  `response_headers` work as in a route.
- When it returns no row, as above for a client that did not ask for HTML, or fails itself, the answer stays as it was.
- A status that a route sets itself with `response_status` is that route's answer, not a failure, and is left alone.

`$path` and `$detail` can hold what a stranger typed, so escape them in HTML, with a
[template](html-pages.md#errors-as-pages) or `html_escape` from DuckDB's `inet` extension. `DROP ERROR HANDLER FOR 404` removes
one, and `quackapi_error_handlers()` lists them.

By default a 500 says what went wrong in the SQL, without quoting it, which helps while you build. `hide_errors := true` on
`quackapi_serve` sends `Internal Server Error` instead; the log keeps the details and the SQL. A 409 or 422 keeps its
status and loses the database's words, which can hold values. What `quackapi_error` says is sent as it is.

---

## Content types via column names

### JSON (default)

Multi-column (or non-magic single column) → `application/json` **array** of objects by default (`ENVELOPE object` for a bare object). Types follow DuckDB:

```sql
CREATE ROUTE page_json GET '/json' AS
SELECT 'world' AS msg, 42 AS n, true AS ok, NULL::INTEGER AS missing;
```

```sh
curl http://127.0.0.1:8000/json
# [{"msg":"world","n":42,"ok":true,"missing":null}]
# Content-Type: application/json
```

### HTML

Single column named `html`:

```sql
CREATE ROUTE page_html GET '/page' AS
SELECT '<h1>hi</h1>' AS html;
```

```sh
curl -i http://127.0.0.1:8000/page
# Content-Type: text/html; charset=utf-8
# <h1>hi</h1>
```

Never add a value to HTML with `||`: a visitor's text could then run as a script. [HTML pages](html-pages.md) shows
templates, which escape it, and forms.

### Plain text

Single column named `text`:

```sql
CREATE ROUTE page_text GET '/plain' AS
SELECT 'hello' AS text;
```

```sh
curl -i http://127.0.0.1:8000/plain
# Content-Type: text/plain; charset=utf-8
# hello
```

---

## CORS (optional)

CORS is **off** by default. Enable with a setting or a serve named parameter:

```sql
SET quackapi_cors_origins = '*';
-- or: SET quackapi_cors_origins = 'https://app.example,https://admin.example';

SELECT * FROM quackapi_serve(8000, cors_origins := '*');
```

With CORS on, OPTIONS preflight returns **204** and CORS headers. Without CORS, OPTIONS on a normal route returns **405** + `Allow` (FastAPI default without middleware).

---

## Next

- [Auth](auth.md)  
- [OpenAPI](openapi.md)
