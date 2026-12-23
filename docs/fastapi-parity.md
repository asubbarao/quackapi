# quackapi compared with FastAPI

Both were run, not read about. `test/side_by_side/` holds one shop built twice, with FastAPI in
[`app.py`](../test/side_by_side/app.py) and with quackapi in [`app.sql`](../test/side_by_side/app.sql), over the same
DuckDB engine. The GraphQL half of the FastAPI shop is
[`shop_graphql.py`](../test/side_by_side/shop_graphql.py), written with [Strawberry](https://strawberry.rocks) and its
data loaders. [`compare.py`](../test/side_by_side/compare.py) starts both, asks them the same questions over HTTP and
writes the table below. CI repeats the questions on every change and fails if quackapi gets one wrong.

"no" means that the server does not do it as installed. For FastAPI most of these can be added with code or another
package, and one is a choice: Pydantic sends a decimal as text so that no digit is lost, and quackapi sends a number.
Speed is measured separately, in [`bench/`](../bench/README.md).

<!-- compare.py --minutes 5 --markdown -->
| | Quackapi | FastAPI |
|---|---|---|
| **Requests** | | |
| A wrong type in the path is a 422 that names the parameter | yes | yes |
| All mistakes in a body come back at once, in order | yes | yes |
| A mistake deep inside a body is named at its exact place | yes | yes |
| A rule over a whole nested body, with its own message | yes | yes |
| A value outside an enum is refused, with the allowed values | yes | yes |
| A repeated query value becomes a list (?genre=a&genre=b) | yes | yes |
| Dates are parsed, and 31 February is refused | yes | yes |
| A path parameter can hold slashes | yes | yes |
| A path that climbs out with .. is refused before the handler sees it | yes | no |
| A 64 MB body is refused without any setting | yes | no |
| File upload | yes | yes |
| **Answers** | | |
| Create: 201 with the new row and its Location | yes | yes |
| A duplicate is a 409 | yes | yes |
| The handler picks 404 and its message at run time | yes | yes |
| A decimal column is a JSON number | yes | no |
| Cookies are read and set | yes | yes |
| Large answers are compressed when the client asks | yes | yes |
| The same URL as CSV, by asking for text/csv | yes | no |
| A CSV export arrives while the query still runs | yes | yes |
| Server-sent events | yes | yes |
| WebSocket | yes | yes |
| 500 WebSockets open at once, and the server still answers others | yes | yes |
| **GraphQL** | | |
| Rows inside rows: essays, their authors, and those authors' essays | yes | yes |
| A mutation answers with the new row and what belongs to it | yes | yes |
| One part that fails is null with an error, and the others are answered | yes | yes |
| Tools can read the schema, and a page at /graphql tries queries | yes | yes |
| Any list can be filtered, sorted, paged and counted without code for it | yes | no |
| Two writes in one mutation are undone together when the second fails | yes | no |
| A query for more than 100,000 nested rows is refused without any setting | yes | no |
| **Security** | | |
| An API key guards a route | yes | yes |
| Login against a salted password hash | yes | yes |
| Cross-origin requests work for the listed site only | yes | yes |
| **Docs** | | |
| /docs, /redoc and an OpenAPI 3.1 document | yes | yes |
| The document describes the body, its limits and its allowed values | yes | yes |
| **Running it** | | |
| Work after the answer (sign up now, send mail later) | yes | yes |
| Health check without writing one | yes | no |
| 60 clients on a query that never ends do not stop the others | yes | no |
| A query that never ends is stopped after 30 seconds without any setting | yes | no |

| Measured | Quackapi | FastAPI |
|---|---|---|
| Start to first answer, median of 10 | 372 ms | 565 ms |
| Memory when idle | 71 MB | 117 MB |
| Memory after the first tenth of 5 minutes, 16 clients | 188 MB | 176 MB |
| Memory in the last tenth | 203 MB | 195 MB |
| Requests answered in that time | 514,118 | 143,643 |
| Wrong or missing answers | 0 | 0 |
| A GraphQL query for 20 authors with 400 essays, 8 clients, median | 24.7 ms | 257.8 ms |
| Such queries a second | 307 | 30 |

Lines of code: app.sql 76, app.py 185, shop_graphql.py 90.
Run 2026-12-23: fastapi 0.168.4, strawberry-graphql 0.348.0, uvicorn 0.54.0, pydantic 2.13.5, duckdb 2.0.0, Python 3.13.18.
<!-- end -->

The last table comes from one shared 4-core machine, with the load on the same cores and one FastAPI process, as
`uvicorn app:app` starts it. Read it for steadiness, not for speed. Both servers keep the books that the clients add,
which is most of the growth in memory.

The GraphQL query reads the same rows from the same DuckDB engine on both sides. Strawberry turns each row into Python
objects and runs one data loader per relation, and Quackapi builds the answer inside one SQL statement.

## Reasons to choose FastAPI

These come from what quackapi is, and are not going to be closed:

- **Your handler needs Python.** A quackapi handler is a SQL query. It can call other services
  ([`quackapi_get`, `quackapi_post`](curl_httpfs.md)) and any DuckDB extension, but not a Python library, a model in
  memory or an SDK. If most of your routes are Python code, use FastAPI.
- **Validators and dependencies written in Python.** Here a rule is a constraint on a `PARAM`, a JSON Schema, or a
  line of SQL that calls `quackapi_error`, and shared steps are [middleware](MIDDLEWARE.md) or a [group](guide/groups.md).
- **The ecosystem.** FastAPI has years of answers, plugins and people who know it.
- **Many writers.** One process writes to a DuckDB file. For a busy checkout keep the data in
  [Postgres](guide/postgres.md), which works from both.
- **A GraphQL schema written by hand.** Strawberry has [more of GraphQL](#graphql) than Quackapi, and its fields can be
  any Python function.
- **HTTPS inside the server.** uvicorn can do it. quackapi needs a proxy, as most uvicorn deployments have anyway.

What is planned is in the [roadmap](ROADMAP.md), and what is missing today is under
[not built](FEATURE_STATUS.md#not-built).

## Where to find what

| FastAPI | quackapi |
|---------|----------|
| `@app.get("/x")` | `CREATE ROUTE r GET '/x' AS SELECT …` |
| `@app.post`, `put`, `patch`, `delete` | `POST`, `PUT`, `PATCH`, `DELETE` in `CREATE ROUTE` |
| Path `{id}: int` | `'/items/:id'` and `$id::INTEGER` |
| `Query(10, le=100)` | `PARAM limit INTEGER DEFAULT 10 LE 100` |
| `Header()`, `Cookie()` | `PARAM x HEADER`, `PARAM s COOKIE` |
| Pydantic body model | `$field` for each field, or [`BODY TYPE` or `BODY SCHEMA`](guide/request-bodies.md) for the whole body |
| `Form()` | the same `$field` |
| `File()`, `UploadFile` | `$file`, `$filename` |
| `status_code=201` | `STATUS 201` |
| `HTTPException(409, "…")` | [`quackapi_error(409, '…')`](guide/headers-cookies-redirects.md#errors-from-a-handler) |
| `HTTPException(404)` for a missing row | `EMPTY STATUS 404` |
| `Query(pattern=…)`, `list[str] = Query()`, `date`, `Decimal`, `Enum` | `PATTERN '…'`, `PARAM tag VARCHAR[]`, any DuckDB type |
| `{name:path}` | `{name:path}` |
| `Response(status_code=…, headers=…)` | columns `response_status` and `response_headers` |
| `StreamingResponse` for an export | [`WITH (stream := true)`](guide/response-formats.md#large-answers-sent-as-they-are-made) |
| `summary=`, `description=`, `tags=`, `deprecated=` | `SUMMARY`, `DESCRIPTION`, `TAGS`, `DEPRECATED` |
| passlib or pwdlib | [`quackapi_hash_password`, `quackapi_verify_password`](guide/auth.md#passwords) |
| Returning one object | `ENVELOPE object` |
| `RedirectResponse` | `STATUS 307 AS SELECT '/new' AS location` |
| `Response.set_cookie` | a column named `set_cookie` |
| `HTMLResponse`, `PlainTextResponse` | a column named `html` or `text` |
| `response_model` | the columns in your `SELECT` |
| `Depends(api_key)`, `HTTPBearer` | `CREATE AUTH …` and `REQUIRE …` |
| `Security(…, scopes=[…])` | [`REQUIRE … SCOPE '…'`](guide/api-keys.md#scopes) |
| An API key table with expiry, quotas and usage (your own code) | [built in](guide/api-keys.md) |
| `APIRouter(prefix=…, dependencies=…)` | `CREATE GROUP v1 WITH (prefix=…, auth=…)` |
| `@app.middleware("http")` | [`CREATE MIDDLEWARE`](MIDDLEWARE.md) |
| `CORSMiddleware` | `cors_origins := '…'` in `quackapi_serve` |
| `GZipMiddleware` | built in, see [compression](guide/compression.md) |
| `BackgroundTasks`, Celery | [`ASYNC` on a route](guide/background-jobs.md), [`CREATE QUEUE`](guide/queue.md) |
| Strawberry types, resolvers and data loaders | [`CREATE GRAPHQL FOR TABLE`](guide/graphql.md), and `CREATE GRAPHQL FOR ROUTE` for a query of your own |
| Server-sent events, `WebSocket` | [`CREATE STREAM … GET` and `CREATE STREAM … WS`](guide/stream.md) |
| `StaticFiles` | [`CREATE STATIC assets '/assets' FROM './static'`](guide/static-files.md) |
| `FileResponse(filename=…)` | `CREATE STATIC … WITH (download = true)` |
| `lifespan` | [`CREATE HOOK … ON START` and `ON STOP`](guide/hooks.md) |
| fastapi-cache | [`CACHE`](guide/cache.md) |
| fastapi-pagination | [`PAGINATE BY id`](guide/pagination.md) |
| `TestClient` | `quackapi_request('GET', '/x')`, called from SQL |
| `/openapi.json`, `/docs`, `/redoc` | the same addresses |
| 422 errors | the same `{"detail":[{"loc","msg","type"}]}` shape |

What has no equivalent, such as HTTPS, is under
[not built](FEATURE_STATUS.md#not-built).

## GraphQL

FastAPI's documentation recommends Strawberry for GraphQL. You write a type for each table, a resolver for each list and
relation, and a data loader for each relation so that a list does not run one query per row. Filters, order, paging and
limits on a query are yours to write as well. In Quackapi the tables decide all of that, and related rows are joined in
the database.

Strawberry has these and Quackapi does not:

- subscriptions,
- Relay connections and federation,
- fields computed in Python, and types that differ from the tables. Here a view or a
  [route](guide/graphql.md#routes-as-fields) does part of that,
- several operations sent in one request.

## What behaves differently

| | quackapi | FastAPI |
|---|---|---|
| An answer with one row | a list with one object, unless the route says `ENVELOPE object` | whatever the function returns |
| A whole number too large for 64 bits | 422 | accepted, because Python integers have no limit |
| Which fields are sent | exactly the columns of the `SELECT` | the whole object, unless there is a `response_model` |
| A missing value that is not a path value | reported in `query`, or in `body` when the request has a JSON body | reported where it was declared |
| Custom validators in Python | not run; write the check in SQL or JSON Schema | run |

[Validation compared with Pydantic](PYDANTIC_PARITY.md) goes further into body checks.

## How this is tested

`test/conformance/` sends real HTTP requests to a running server and compares each answer with what FastAPI's
documentation says. It covers parameters, validation, routing, methods, status codes, content types, sign-in,
OpenAPI and SQL endpoints. CI runs it on every change.

```sh
bash test/conformance/run.sh
python3 test/conformance/render_scorecard.py
```

`test/ultra/` sends the same requests to a FastAPI app and a quackapi server side by side and compares the answers.

To bring over an existing app, start with [reading its routes and models](from-fastapi.md).
