# What is built and what is not

For DuckDB 2.0.0, as the code in this repository stands. What has been released is in the
[changelog](../CHANGELOG.md).

## Built

Each row names the test that proves it. Test names without a folder are in `test/sql/`.

| Feature | Guide | Test |
|---|---|---|
| Routes: GET, POST, PUT, PATCH, DELETE, HEAD, path and query values | [Routes](guide/routes-and-params.md) | `quackapi_routes.test`, `test/conformance/` |
| Typed parameters with defaults and limits, 422 errors | [Routes](guide/routes-and-params.md) | `quackapi_native_validation.test`, `test/conformance/` |
| JSON, form, multipart and raw binary bodies | [Request bodies](guide/request-bodies.md) | `quackapi_request.test`, `quackapi_raw_blob.test` |
| Whole-body checks with `BODY TYPE` and `BODY SCHEMA` | [Request bodies](guide/request-bodies.md) | `quackapi_native_validation.test`, `quackapi_batteries.test` |
| Headers, cookies, redirects, status codes | [Headers](guide/headers-cookies-redirects.md) | `test/conformance/` |
| JSON, NDJSON, CSV, Parquet, Arrow, HTML and text answers | [Response formats](guide/response-formats.md) | `quackapi_format.test`, `quackapi_arrow.test`, `quackapi_parquet_native.test` |
| One object instead of a list, and a status for "no rows" | [Response formats](guide/response-formats.md) | `quackapi_envelope.test` |
| Sign-in by API key and JWT (HS256) | [Auth](guide/auth.md) | `quackapi_auth.test`, `quackapi_jwt_claims.test` |
| Row access and masking policies | [Policies](guide/policies.md) | `quackapi_policy.test` |
| Route groups with a shared prefix and sign-in | [Groups](guide/groups.md) | `quackapi_group.test` |
| List and get endpoints made from a table | [Table API](guide/table-api.md) | `quackapi_table_api.test` |
| SQL before and after each request | [Middleware](MIDDLEWARE.md) | `quackapi_middleware.test` |
| Rate limits | [DDL reference](reference/ddl.md) | `quackapi_rate_limit.test` |
| Server-sent events and WebSockets | [Streams](guide/stream.md) | `quackapi_stream.test`, `test/cpp/quackapi_websocket_test.cpp` |
| Job queue with retries | [Queues](guide/queue.md) | `quackapi_queue.test` |
| Routes that also run on a schedule | [Schedules](guide/scheduled-routes.md) | `quackapi_schedule_cronjob.test` |
| Endpoints that run the SQL they are sent | [SQL over HTTP](guide/sql-over-http.md) | `quackapi_exec_route.test`, `quackapi_selfdispatch.test` |
| What a server is doing now, cancelling a request, numbers per route | [Running a server](guide/running-a-server.md) | `quackapi_live.test`, `test/python/test_live_requests.py` |
| Admin page | [The admin page](guide/admin-page.md) | `quackapi_admin.test`, `test/python/test_admin_page.py`, `test/python/test_admin_page_browser.py` |
| Calls to other services | [Outbound HTTP](curl_httpfs.md) | `quackapi_get.test`, `quackapi_post_typed_rows.test` |
| Read-only GraphQL over chosen tables | [GraphQL](guide/graphql-v0.md) | `quackapi_graphql.test` |
| `/openapi.json`, `/docs`, `/redoc` | [OpenAPI](guide/openapi.md) | `quackapi_openapi_contract_regression.test` |
| Static files, CORS | [Static files](guide/static-files.md) | `quackapi_static_precedence.test`, `test/ultra/` |
| gzip and zstd | [Compression](guide/compression.md) | `quackapi_compression.test` |
| Request log, recent requests, request ids | [Running a server](guide/running-a-server.md) | `quackapi_access_log.test`, `quackapi_requests_ring.test` |
| Limits on time, size and memory | [Request budgets](RESOURCE_LIMITS.md) | `quackapi_resource_limits.test` |
| Calling a route from SQL, for tests | [`test/README.md`](../test/README.md) | `quackapi_request.test` |
| Reading routes and models out of FastAPI, Rails, Express and Gin code | [Import](from-fastapi.md) | `quackapi_from_x_native.test` |
| SQL files that write a route out as FastAPI and TypeScript | [`quack_to_fastapi`](../bridges/to_fastapi/README.md) | `bridges/to_fastapi/example/test_app.py`, not run by CI |

## Not built

| Missing | What to do today |
|---|---|
| Sign-in through Google, Okta and similar (OpenID Connect) | Sign in at a proxy or another service that issues HS256 JWTs |
| RS256 and other JWT signatures; checks of a JWT's issuer and audience | Compare the claims you need in the handler, as `$claims_iss` and so on |
| Browser sessions and CSRF tokens | |
| `REQUIRE` and middleware on event streams and WebSockets | Protect the path at a proxy |
| HTTPS | Put nginx, Caddy or similar in front |
| `ETag` and cached answers | Cache at a proxy |
| A URL prefix for static files | Put the files in a subfolder of `static_dir` |
| Create, update and delete endpoints made from a table | Write the route yourself, as in the [orders example](../examples/orders/README.md) |
| GraphQL mutations, nested relations and schema introspection | |
| Checking an answer against a declared schema | The `SELECT` list decides which fields are sent |
| Hooks at server start and stop | Run SQL before `quackapi_serve` and after `quackapi_stop` |
| RFC 9457 "problem details" errors | Errors use FastAPI's shape |
| Sending a large answer piece by piece | Answers are built in memory first; see [request budgets](RESOURCE_LIMITS.md) |

What is planned next, and what was considered and turned down, is decided in the project's roadmap. Older design
notes for some of these are in the [archive](archive/README.md).
