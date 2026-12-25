# Routes, typed params, and 422

You already know routes. In quackapi a route is a **named** HTTP endpoint whose handler is **SQL**.

All examples below were run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## Create a route

```sql
CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
```

```sh
curl http://127.0.0.1:8000/hello
# [{"msg":"world"}]
# HTTP 200
```

### What each piece means

| Piece | Role |
|-------|------|
| `hello` | Registry name (for `DROP ROUTE` / inspect) |
| `GET` | HTTP method |
| `'/hello'` | Path pattern (must start with `/` unless the route is in a [GROUP](groups.md)) |
| `AS SELECT …` | Handler — any SQL that returns a result |

Methods: `GET`, `POST`, `PUT`, `DELETE`, `PATCH`, `HEAD`.

### Long-running handlers (`TIMEOUT` / `timeout_sec`)

A handler that runs for more than 30 seconds is stopped, and the client gets a 504. Give a route that needs longer
(a heavy report, browser automation) its own limit. It can also be shorter than the server's:

```sql
CREATE ROUTE slow GET '/slow'
  WITH (timeout_sec := 180)
  AS SELECT count(*) AS n FROM range(1_000_000) a, range(1_000) b;
-- or: CREATE ROUTE slow GET '/slow' TIMEOUT '3m' AS …
```

Routes without one keep the limits of the server: `query_timeout_ms` for the SQL, `read_timeout_sec` and
`write_timeout_sec` for the connection. `SELECT name, timeout_sec FROM quackapi_routes();` lists them, with `0` for the
server's. When a client should not wait that long at all, make the route [`ASYNC`](background-jobs.md).

---

## Path parameters

Use `:name` or `{name}` in the pattern. The value binds as `$name`.

```sql
CREATE ROUTE item GET '/items/:id' AS
SELECT $id::INTEGER AS id;
```

```sh
curl http://127.0.0.1:8000/items/42
# [{"id":42}]

curl http://127.0.0.1:8000/items/abc
# {"detail":[{"loc":["path","id"],"msg":"Input should be a valid integer, unable to parse string as an integer","type":"int_parsing"}]}
# HTTP 422
```

`{name:path}` at the end of a pattern takes the rest of the path, slashes included. A path that contains `..`
is refused with 404 before the handler sees it.

```sql
CREATE ROUTE files GET '/files/{name:path}' AS SELECT $name AS name;
-- GET /files/2026/report.pdf → [{"name":"2026/report.pdf"}]
```

A path parameter is a whole segment: `/items/{id}`, not `/items/{id}.json` or `/items/{id:int}`. Give it a type with a
cast or with [`PARAM`](#param-types-defaults-constraints). `CREATE ROUTE` refuses a path that could never work.

When more than one pattern fits, the one that says more about the path wins, whichever was created first:
`/users/me` before `/users/:id`, and `/users/:id` before `/{rest:path}`.

Nested paths work the same way:

```sql
CREATE ROUTE get_post GET '/users/:id/posts/:post_id' AS
SELECT $id::INTEGER AS user_id, $post_id::INTEGER AS post_id;
```

---

## Query parameters

Any `$name` the handler needs that is **not** a path capture is taken from the query string (or body — see [request bodies](request-bodies.md)).

```sql
CREATE TABLE users AS
SELECT * FROM (VALUES
  (1, 'alice', 30),
  (2, 'bob', 25),
  (3, 'carol', 40)
) t(id, name, age);

CREATE ROUTE search GET '/search' AS
SELECT id, name, age FROM users
WHERE name ILIKE $q::VARCHAR || '%'
ORDER BY id;
```

```sh
curl 'http://127.0.0.1:8000/search?q=a'
# [{"id":1,"name":"alice","age":30}]
```

Missing required params (no default) → **422**.

---

## PARAM: types, defaults, constraints

`PARAM` is the explicit FastAPI-`Query`-style surface. Use it when you want defaults or bounds without relying only on casts.

```sql
CREATE ROUTE search_limit GET '/search_limit'
  PARAM limit INTEGER DEFAULT 10 LE 100
  AS
SELECT id, name, age FROM users
WHERE name ILIKE $q::VARCHAR || '%'
ORDER BY id
LIMIT $limit::INTEGER;
```

| Request | Result |
|---------|--------|
| `?q=a` (no limit) | **200** — default `10` applies |
| `?q=a&limit=2` | **200** — two rows max |
| `?q=a&limit=101` | **422** `less_than_equal` |
| `?q=a&limit=abc` | **422** `int_parsing` |
| `?q=a&limit=1.5` | **422** (strict int — no silent float) |
| `?q=a&limit=1e2` | **422** (scientific notation rejected for int) |
| `?q=a&limit=-1` | **200** `[]` (SQL LIMIT, never a 500) |

Live:

```sh
curl 'http://127.0.0.1:8000/search_limit?q=a'
# [{"id":1,"name":"alice","age":30}]

curl 'http://127.0.0.1:8000/search_limit?q=a&limit=101'
# {"detail":[{"loc":["query","limit"],"msg":"Input should be less than or equal to 100","type":"less_than_equal"}]}
```

### PARAM grammar (summary)

```
PARAM <name> [<type>] [HEADER|COOKIE|QUERY [wire-name]]
      [DEFAULT <literal>]
      [GE|GT|LE|LT <n>]
      [MIN_LENGTH|MAX_LENGTH <n>]
      [PATTERN '<regular expression>'] [MULTIPLE_OF <n>] [MIN_ITEMS|MAX_ITEMS <n>]
      [DESCRIPTION '<text>'] [EXAMPLE '<value>'] [DEPRECATED] [HIDDEN]
```

The type is any DuckDB type: `INTEGER`, `DATE`, `TIMESTAMPTZ`, `UUID`, `DECIMAL(10, 2)`, an `ENUM` you created,
a list such as `VARCHAR[]`, a `STRUCT`, or `JSON` for any JSON value.

A `DEFAULT` is a literal, in quotes when it is a list or an object, and `CREATE ROUTE` checks that it fits the type. The
rules below are not applied to it, so `DEFAULT '' MIN_LENGTH 3` is a search text that may be left out.

```sql
CREATE TYPE genre AS ENUM ('fiction', 'science', 'poetry');

CREATE ROUTE find_books GET '/books'
  PARAM genre genre[] DEFAULT NULL
  PARAM since DATE DEFAULT NULL
  PARAM isbn VARCHAR DEFAULT NULL PATTERN '^[0-9]{13}$'
AS SELECT $genre AS genre, $since AS since, $isbn AS isbn;
```

| Request | Result |
|---|---|
| `?genre=fiction&genre=science` | **200**: a repeated value fills a list |
| `?genre=prose` | **422** at `["query","genre",0]`: Input should be 'fiction', 'science' or 'poetry' |
| `?since=2026-02-31` | **422**: there is no such date |
| `?isbn=12` | **422** `string_pattern_mismatch` |

A `PARAM` that the handler does not use is still checked and described in `/openapi.json`, like an argument that a FastAPI
function ignores.

A value is never changed to make it fit. A `DECIMAL(10, 2)` refuses `1.255`, a `DATE` refuses a time other than midnight,
and an `INTEGER` refuses `1.5`, also inside a list or a `STRUCT` in a JSON body. A `TIMESTAMP` with an offset is converted
to UTC: `10:20+05:00` arrives as `05:20`. A `BOOLEAN` also takes `on` and `off`, because `on` is what a browser sends for a
ticked checkbox.

A `STRUCT` in a JSON body may leave out fields, which are then `NULL`, and fields that the type does not have are ignored.

All mistakes in a request come back in one answer, in the order the parameters are declared.

Constraints:

| Clause | Meaning (FastAPI-shaped error type) |
|--------|-------------------------------------|
| `GE n` | ≥ n → `greater_than_equal` |
| `GT n` | > n → `greater_than` |
| `LE n` | ≤ n → `less_than_equal` |
| `LT n` | < n → `less_than` |
| `MIN_LENGTH n` / `MAX_LENGTH n` | string length |
| `MULTIPLE_OF n` | `multiple_of` |
| `MIN_ITEMS n` / `MAX_ITEMS n` | number of values in a list → `too_short`, `too_long` |
| `PATTERN 'regex'` | the text matches → `string_pattern_mismatch`. RE2 syntax; write `^…$` to match all of it, and `(?i)` in front to ignore upper and lower case |

`GE`, `GT`, `LE`, `LT` and `MULTIPLE_OF` compare numbers, so a `DATE` cannot have them. On a list, every rule but
`MIN_ITEMS` and `MAX_ITEMS` holds for each element.

For a list, every limit but `MIN_ITEMS` and `MAX_ITEMS` holds for each value.

`WITH (extra := 'forbid')` on the route refuses every query value or body field that the route does not use, with
`extra_forbidden`. Without it they are ignored.

Header/cookie sources are covered in [headers & cookies](headers-cookies-redirects.md).

---

## Several statements in one route

Write the handler between `$$` and `$$` to run several statements. They share one transaction: either all of them
happen or none does.

```sql
CREATE SEQUENCE order_ids;
CREATE TABLE stock (item VARCHAR PRIMARY KEY, in_stock INTEGER CHECK (in_stock >= 0));
CREATE TABLE orders (id INTEGER PRIMARY KEY DEFAULT nextval('order_ids'), customer VARCHAR NOT NULL);
CREATE TABLE order_lines (order_id INTEGER, item VARCHAR, qty INTEGER);
INSERT INTO stock VALUES ('pen', 5), ('ink', 1);

CREATE ROUTE place_order POST '/orders' STATUS 201 ENVELOPE object
  PARAM customer VARCHAR MIN_LENGTH 1
  PARAM lines STRUCT(item VARCHAR, qty INTEGER)[] MIN_ITEMS 1
AS $$
  LET new_order AS INSERT INTO orders (customer) VALUES ($customer) RETURNING id;
  LET wanted AS SELECT unnest($lines, recursive := true);
  INSERT INTO order_lines SELECT id, item, qty FROM new_order, wanted;
  UPDATE stock SET in_stock = in_stock - qty FROM wanted WHERE stock.item = wanted.item RETURNING stock.item;
  SELECT id, (SELECT count(*) FROM wanted) AS lines FROM new_order;
$$;
```

```sh
curl -X POST http://127.0.0.1:8000/orders -H 'Content-Type: application/json' \
  -d '{"customer":"ada","lines":[{"item":"pen","qty":2}]}'
# {"id":1,"lines":1}

curl -X POST http://127.0.0.1:8000/orders -H 'Content-Type: application/json' \
  -d '{"customer":"bob","lines":[{"item":"pen","qty":1},{"item":"ink","qty":2}]}'
# HTTP 422: there is one ink. The order, its lines and the pen are all taken back.
```

- `LET name AS <statement>;` keeps the rows of a statement for the ones after it.
- The answer is the result of the last statement.
- `quackapi_error` in any statement ends the request and takes back what the earlier ones did.
- `SELECT`, `INSERT`, `UPDATE`, `DELETE` and `MERGE` work. `BEGIN`, `COMMIT` and `CREATE` do not.

### When requests write at the same time

Two requests that change the same row cannot both go through at once. quackapi runs the later handler again, all of it,
for up to 5 seconds, so that many orders for one pen at once all count. After that the answer is 409 with `Retry-After`.
A handler that calls another service is [not run again](../RESOURCE_LIMITS.md).

**End every `UPDATE` of a table that has a key or an index with `RETURNING`, or none of them.** DuckDB does not notice the
conflict between an `UPDATE` with `RETURNING` and one without, and one of the two changes is lost although both requests
succeed. The same holds for `MERGE` and for `INSERT … ON CONFLICT DO UPDATE`.

- With `RETURNING` is the usual choice. The routes of the [table API](table-api.md) use it too.
- Without it, if another table refers to this one with `REFERENCES`: DuckDB refuses `UPDATE … RETURNING` on a row that is
  referred to, and the answer is 409. The table API leaves it out for such a table. `SELECT` the changed row in the next
  statement.

**A check does not see what another request is about to write.** Say a team must keep one owner. If two owners step down at
the same moment, each request still sees the other owner, and the team ends up with none. Let every request that depends
on the check first change one row that they share. Then one of them has to run again, and sees what the other did:

```sql
CREATE TABLE teams (id INTEGER PRIMARY KEY, changes INTEGER DEFAULT 0);
CREATE TABLE members (team INTEGER, name VARCHAR, role VARCHAR);
INSERT INTO teams (id) VALUES (1);
INSERT INTO members VALUES (1, 'ada', 'owner'), (1, 'bob', 'owner');

CREATE ROUTE step_down POST '/teams/:team/members/:name/step-down' PARAM team INTEGER AS $$
  UPDATE teams SET changes = changes + 1 WHERE id = $team RETURNING id;
  UPDATE members SET role = 'member' WHERE team = $team AND name = $name RETURNING name;
  SELECT CASE WHEN EXISTS (FROM members WHERE team = $team AND role = 'owner') THEN 'done'
              ELSE quackapi_error(409, 'A team needs an owner') END AS result;
$$;
```

The value has to change: DuckDB skips `SET changes = changes`. A rule that a `PRIMARY KEY`, `UNIQUE` or `CHECK` states
needs none of this, since DuckDB holds it for every request.

---

## The 422 shape (memorize this)

Every client input failure uses the same envelope:

```json
{
  "detail": [
    {
      "loc": ["path" | "query" | "header" | "cookie" | "body", "<name>"],
      "msg": "human-readable message",
      "type": "int_parsing | less_than_equal | missing | …"
    }
  ]
}
```

| `loc[0]` | Where the bad value came from |
|----------|--------------------------------|
| `path` | Path segment (`:id`) |
| `query` | Query string |
| `header` | Request header |
| `cookie` | Cookie |
| `body` | JSON / form / multipart / schema |

This matches FastAPI’s `RequestValidationError` shape, with the `type` and `msg` of Pydantic 2, so existing client code
often just works. [Every type](../PYDANTIC_PARITY.md#error-types) is in the notes on Pydantic.

---

## Strict integers

Path and query integers reject floats and scientific notation:

```sh
curl http://127.0.0.1:8000/items/1.5
# {"detail":[{"loc":["path","id"],"msg":"Input should be a valid integer, unable to parse string as an integer","type":"int_parsing"}]}
# HTTP 422
```

Leading zeros are fine (`/users/01` → id `1`).

---

Errors that the handler decides on are in
[Errors from a handler](headers-cookies-redirects.md#errors-from-a-handler).

---

## Status codes on success

Default success status is **200**. Override with `STATUS`:

```sql
CREATE ROUTE create_user POST '/users' STATUS 201 AS
SELECT $name::VARCHAR AS name, $age::INTEGER AS age;
```

```sh
curl -X POST 'http://127.0.0.1:8000/users?name=dave&age=35' \
  -H 'Content-Type: application/json' -d '{}'
# [{"name":"dave","age":35}]
# HTTP 201
```

(JSON body binding for the same route is in [request bodies](request-bodies.md).)

---

## How values are written as JSON

The [OpenAPI document](openapi.md) describes the same forms, and they are the same at any depth inside a `STRUCT`,
`LIST` or `MAP`.

| DuckDB type | JSON |
|-------------|------|
| Integers, `DECIMAL`, `DOUBLE` | Number; NaN and infinity are `null` |
| `JSON` | The value itself, not a string holding it |
| `STRUCT`, `MAP` | Object; map keys that aren't strings are written as strings |
| `LIST`, `ARRAY`, `TUPLE` (`row(…)`) | Array |
| `UNION`, `VARIANT` | The JSON of the value it holds |
| `TIMESTAMP` | `"2026-02-28T21:59:59.500000"`, with no fraction when it is zero |
| `TIMESTAMPTZ` | The same in UTC, ending in `Z` |
| `TIME`, `TIMETZ` | `"01:02:03.250000"`, `"01:02:03+05:30"` |
| Everything else | String, as DuckDB prints it |

To send another form, return a string: `strftime(ts, '%d %b %Y')`, or `payload::VARCHAR` for JSON as text. `text`, `html`
and top-level CSV values keep DuckDB's own text; lists, arrays, tuples, structs and maps in CSV are JSON. As in DuckDB's own CSV files,
NULL is an empty field and an empty string is `""`.

Two columns with the same name get the names that `CREATE TABLE AS` would give them, `id` and `id_1`, because most
readers of JSON keep only one value per name.

## 404, 405, trailing slash

```sh
curl http://127.0.0.1:8000/nope
# {"detail":"Not Found"}
# HTTP 404

curl -X POST http://127.0.0.1:8000/health -H 'Content-Type: application/json' -d '{}'
# {"detail":"Method Not Allowed"}
# HTTP 405
# Allow: GET, HEAD

curl -sI http://127.0.0.1:8000/health/
# HTTP/1.1 307
# Location: /health
```

- Wrong method → **405** with an **`Allow`** header.
- GET routes auto-answer **HEAD** (empty body). The handler runs as it does for GET, its writes included, so a link
  preview can count as a download. A `HEAD` route on the same path answers in its place.
- Extra trailing slash → **307** to the registered form (Starlette-style).
- OPTIONS without CORS → **405** + `Allow` (same as FastAPI without middleware). With CORS enabled, OPTIONS can return **204** preflight — see serve `cors_origins` in [functions reference](../reference/functions.md).

---

## Inspect and drop

```sql
SELECT name, method, pattern, status, handler, require_auth
FROM quackapi_routes();

DROP ROUTE hello;
CREATE OR REPLACE ROUTE hello GET '/hello' AS SELECT 'again' AS msg;
```

`CREATE OR REPLACE` does not leave a half-applied route if validation fails.

---

## Next

- [Request bodies](request-bodies.md) — JSON, form, multipart, BODY SCHEMA  
- [Headers, cookies, redirects](headers-cookies-redirects.md)
