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
| Several files in one field | yes | yes |
| A field that nobody asked for is refused, on routes that say so | yes | yes |
| Several statements that all happen or none does | yes | yes |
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
| Server-sent events as the answer to a POST | yes | yes |
| An error page of your own | yes | yes |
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
| Another list of sites for one route | yes | no |
| User name and password in the browser's own window (HTTP Basic) | yes | yes |
| The Authorize button of /docs signs in with a name and password | yes | yes |
| A route where signing in is optional | yes | yes |
| Only the listed host names are answered | yes | yes |
| Headers against sniffing and framing, with one setting | yes | no |
| **Docs** | | |
| /docs, /redoc and an OpenAPI 3.1 document | yes | yes |
| The document describes the body, its limits and its allowed values | yes | yes |
| **Running it** | | |
| Work after the answer (sign up now, send mail later) | yes | yes |
| Part of the API can stay in another running server | yes | no |
| Health check without writing one | yes | no |
| 60 clients on a query that never ends do not stop the others | yes | no |
| A query that never ends is stopped after 30 seconds without any setting | yes | no |

| Measured | Quackapi | FastAPI |
|---|---|---|
| Start to first answer, median of 10 | 426 ms | 757 ms |
| Memory when idle | 67 MB | 130 MB |
| Memory after the first tenth of 5 minutes, 16 clients | 187 MB | 193 MB |
| Memory in the last tenth | 201 MB | 206 MB |
| Requests answered in that time | 475,555 | 119,579 |
| Wrong or missing answers | 0 | 0 |

Lines of code: app.sql 104, app.py 260, shop_graphql.py 90.
Run 2026-12-23: fastapi 0.168.4, strawberry-graphql 0.348.0, uvicorn 0.58.0, pydantic 2.14.4, duckdb 2.0.0, Python 3.13.18.
<!-- end -->

The last table comes from one shared 4-core machine, with the load on the same cores and one FastAPI process, as
`uvicorn app:app` starts it. Read it for steadiness, not for speed. Both servers keep the books that the clients add,
which is most of the growth in memory.

A GraphQL query for 20 authors with their 400 essays has a measurement of its own, with the same two cores for both servers, two FastAPI
processes, and the load on another core. Quackapi answered 140 a second and FastAPI 55, 8 clients, 2.56 times as many (2.52 to 2.62, 100 paired
repeats on 2026-12-31 by [`graphql_speed.py`](../test/side_by_side/graphql_speed.py)). Half of the answers took under 55 ms and 138 ms.
An earlier table here said 341 against 29, because FastAPI had one process and Quackapi all four cores.

The query reads the same rows from the same DuckDB engine on both sides. Strawberry turns each row into Python
objects and runs one data loader per relation, and Quackapi builds the answer inside one SQL statement.

## Reasons to choose FastAPI

These come from what quackapi is, and are not going to be closed:

- **Your handler needs Python.** A quackapi handler is a SQL query. It can [call other
  services](guide/call-other-services.md) and any DuckDB extension, but not a Python library, a model in
  memory or an SDK. If most of your routes are Python code, use FastAPI. If a few are, keep those in FastAPI
  [behind quackapi](guide/from-fastapi.md).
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
| `File()`, `UploadFile`, `list[UploadFile]` | `$file`, `$filename`, or [`PARAM photos UPLOAD[]`](guide/request-bodies.md#several-files-their-names-and-types). `UploadFile` moves a large file to disk; [`PARAM video FILE`](guide/request-bodies.md#large-files-on-disk) does |
| `ConfigDict(extra="forbid")` | `WITH (extra := 'forbid')` |
| A session with several statements and one commit | [`AS $$ …; …; $$`](guide/routes-and-params.md#several-statements-in-one-route) |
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
| `response_model` | the columns in your `SELECT`, and [`RETURNS (…)`](guide/response-formats.md#promise-the-columns-of-an-answer) to promise them |
| `@app.exception_handler(404)` | [`CREATE ERROR HANDLER FOR 404`](guide/headers-cookies-redirects.md#your-own-error-pages) |
| `Depends(api_key)`, `HTTPBearer` | [`CREATE AUTH …`](guide/auth.md) and `REQUIRE …` |
| `APIKeyQuery`, `APIKeyCookie` | `AS API_KEY (QUERY 'key', COOKIE 'key')` |
| `HTTPBasic` | [`AS BASIC (SELECT …)`](guide/auth.md#user-name-and-password-http-basic) |
| `OAuth2PasswordBearer(tokenUrl=…)` | [`TOKEN_URL '/token'`](guide/auth.md#the-authorize-button-of-docs) |
| `auto_error=False` | `REQUIRE … OPTIONAL` |
| `Security(…, scopes=[…])` | [`REQUIRE … SCOPE '…'`](guide/api-keys.md#scopes) |
| An API key table with expiry, quotas and usage (your own code) | [built in](guide/api-keys.md) |
| `APIRouter(prefix=…, dependencies=…)` | `CREATE GROUP v1 WITH (prefix=…, auth=…)` |
| `@app.middleware("http")` | [`CREATE MIDDLEWARE`](MIDDLEWARE.md) |
| `CORSMiddleware` | `cors_origins := '…'` in `quackapi_serve`, and `CORS '…'` on one route |
| `TrustedHostMiddleware`, `HTTPSRedirectMiddleware` | [`trusted_hosts`, `https_redirect`](guide/running-a-server.md#which-sites-and-hosts-may-use-it) |
| `GZipMiddleware` | built in, see [compression](guide/compression.md) |
| `subprocess.run`, `asyncio.create_subprocess_exec` | [`quackapi_run`, `quackapi_run_lines`](guide/run-programs.md) |
| `BackgroundTasks`, Celery | [`ASYNC` on a route](guide/background-jobs.md), [`CREATE QUEUE`](guide/queue.md) |
| Strawberry types, resolvers and data loaders | [`CREATE GRAPHQL FOR TABLE`](guide/graphql.md), and `CREATE GRAPHQL FOR ROUTE` for a query of your own |
| Server-sent events, `WebSocket` | [`CREATE STREAM … GET` and `CREATE STREAM … WS`](guide/stream.md) |
| `EventSourceResponse` from any route | [`FORMAT sse`](guide/stream.md#events-from-a-route) |
| `app.mount("/v1", other_app)` | [`CREATE MOUNT v1 AT '/v1' TO 'http://…'`](guide/from-fastapi.md), for an app that runs on its own |
| nginx in front of several uvicorn machines | [`CREATE MOUNT app AT '/' TO 'http://…', 'http://…'`](guide/from-fastapi.md#several-servers-behind-one-mount) |
| `openapi_extra`, `include_in_schema=False` | `OPENAPI '{…}'`, `HIDDEN` |
| `docs_url`, `redoc_url`, `swagger_ui_parameters` | [the same names](guide/openapi.md#move-or-change-the-pages) |
| `StaticFiles` | [`CREATE STATIC assets '/assets' FROM './static'`](guide/static-files.md) |
| `FileResponse(filename=…)` | `CREATE STATIC … WITH (download = true)` |
| `lifespan` | [`CREATE HOOK … ON START` and `ON STOP`](guide/hooks.md) |
| `fastapi dev`, `uvicorn --reload` | [`quackapi_serve(8000, reload := 'app.sql')`](guide/reload.md), which drops no connection and keeps the old API when the file has a mistake |
| `TestClient` | `quackapi_request('GET', '/x')`, called from SQL |
| `/openapi.json`, `/docs`, `/redoc` | the same addresses |
| 422 errors | the same `{"detail":[{"loc","msg","type"}]}` shape, with [the same types and messages](PYDANTIC_PARITY.md#error-types) |

What has no equivalent, such as HTTPS, is under
[not built](FEATURE_STATUS.md#not-built).

### What people add to FastAPI

| Often added | For | quackapi |
|---|---|---|
| python-multipart | Forms and uploads | built in |
| pwdlib or passlib, PyJWT | Passwords and tokens | [built in](guide/auth.md#passwords) |
| Authlib | Sign-in through Google, Okta and others | [`CREATE LOGIN`](guide/auth.md#signing-in-from-a-browser) |
| slowapi | Rate limits | [`RATE LIMIT`](reference/ddl.md) |
| sse-starlette | Server-sent events | [built in](guide/stream.md) |
| secure | Security headers | [`security_headers := true`](guide/running-a-server.md#which-sites-and-hosts-may-use-it) |
| Celery, arq | Work in the background | [`CREATE QUEUE`](guide/queue.md) |
| APScheduler, fastapi-utils | Work on a timer | [`SCHEDULE`](guide/scheduled-routes.md) |
| fastapi-crudrouter | A whole API from a table | [`CREATE API FOR TABLE`](guide/table-api.md) |
| fastapi-cache2 | Keeping answers | [`CACHE`](guide/cache.md), which also notices when the data changes |
| fastapi-pagination | Lists in pages | [`PAGINATE BY id`](guide/pagination.md) |
| prometheus-fastapi-instrumentator, OpenTelemetry | Metrics and traces | [built in](guide/monitoring.md) |
| sqladmin | An admin page | [one for the server](guide/admin-page.md), not for editing tables |
| fastapi-mcp | Routes as tools for AI assistants, with [sign-in](guide/mcp-tools.md#signing-in-with-oauth) | [`MCP TOOL`](guide/mcp-tools.md) |
| strawberry-graphql | GraphQL | [`CREATE GRAPHQL`](guide/graphql.md), see [below](#graphql) |
| SQLAlchemy, SQLModel | Talking to the database | not needed: a handler is the query |
| Alembic | Changing tables over time | nothing; run your migrations as SQL files |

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
| A 500 | says what went wrong in the SQL, unless you set `hide_errors := true` | says `Internal Server Error` |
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
[`examples/from-fastapi`](../examples/from-fastapi/README.md) is a FastAPI app of 19 endpoints next to its port, with a
test that compares every answer.
