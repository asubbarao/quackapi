# FastAPI features and their quackapi equivalents

If you know FastAPI, use the table to find the quackapi way of doing the same thing.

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
| `HTTPException(404)` for a missing row | `EMPTY STATUS 404` |
| Returning one object | `ENVELOPE object` |
| `RedirectResponse` | `STATUS 307 AS SELECT '/new' AS location` |
| `Response.set_cookie` | a column named `set_cookie` |
| `HTMLResponse`, `PlainTextResponse` | a column named `html` or `text` |
| `response_model` | the columns in your `SELECT` |
| `Depends(api_key)`, `HTTPBearer` | `CREATE AUTH …` and `REQUIRE …` |
| `APIRouter(prefix=…, dependencies=…)` | `CREATE GROUP v1 WITH (prefix=…, auth=…)` |
| `@app.middleware("http")` | [`CREATE MIDDLEWARE`](MIDDLEWARE.md) |
| `CORSMiddleware` | `cors_origins := '…'` in `quackapi_serve` |
| `GZipMiddleware` | built in, see [compression](guide/compression.md) |
| `BackgroundTasks`, Celery | [`CREATE QUEUE`](guide/queue.md) |
| Server-sent events, `WebSocket` | [`CREATE STREAM … GET` and `CREATE STREAM … WS`](guide/stream.md) |
| `StaticFiles` | `static_dir := '…'` in `quackapi_serve` |
| `TestClient` | `quackapi_request('GET', '/x')`, called from SQL |
| `/openapi.json`, `/docs`, `/redoc` | the same addresses |
| 422 errors | the same `{"detail":[{"loc","msg","type"}]}` shape |

What has no equivalent, such as OpenID Connect sign-in, is under
[not built](FEATURE_STATUS.md#not-built).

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
