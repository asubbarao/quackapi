# What is built and what is not

For DuckDB 2.0.0, as the code in this repository stands. What has been released is in the
[changelog](../CHANGELOG.md).

## Built

Each row names the test that proves it. Test names without a folder are in `test/sql/`.

| Feature | Guide | Test |
|---|---|---|
| Routes: GET, POST, PUT, PATCH, DELETE, HEAD, path and query values | [Routes](guide/routes-and-params.md) | `quackapi_request.test`, `quackapi_param_types.test` |
| Typed parameters with defaults and limits, 422 errors | [Routes](guide/routes-and-params.md) | `quackapi_native_validation.test`, `quackapi_error_types.test` |
| JSON, form, multipart and raw binary bodies | [Request bodies](guide/request-bodies.md) | `quackapi_request.test`, `quackapi_raw_blob.test` |
| Whole-body checks with `BODY TYPE` and `BODY SCHEMA` | [Request bodies](guide/request-bodies.md) | `quackapi_native_validation.test` |
| Headers, cookies, redirects, status codes | [Headers](guide/headers-cookies-redirects.md) | `quackapi_handler_answers.test`, `test/side_by_side/compare.py` |
| JSON, NDJSON, CSV, Parquet, Arrow, HTML and text answers | [Response formats](guide/response-formats.md) | `quackapi_answer_values.test`, `quackapi_exec_route.test`, `quackapi_parquet_native.test`, `test_arrow.py` |
| One object instead of a list, and a status for "no rows" | [Response formats](guide/response-formats.md) | `quackapi_envelope.test` |
| Any DuckDB type as a parameter, patterns, repeated values, the rest of a path | [Routes](guide/routes-and-params.md) | `quackapi_param_types.test` |
| Status, headers and errors decided by the handler; 409 and 422 for broken constraints | [Errors](guide/headers-cookies-redirects.md#errors-from-a-handler) | `quackapi_handler_answers.test` |
| Several statements in one transaction | [Routes](guide/routes-and-params.md#several-statements-in-one-route) | `quackapi_script.test` |
| Declared answer columns, refusing fields nobody asked for | [Response formats](guide/response-formats.md#promise-the-columns-of-an-answer) | `quackapi_returns.test` |
| Several uploads with name and type, repeated headers | [Request bodies](guide/request-bodies.md#several-files-their-names-and-types) | `quackapi_uploads.test`, `test/python/test_web_edge.py` |
| Your own error pages | [Errors](guide/headers-cookies-redirects.md#your-own-error-pages) | `quackapi_error_handler.test` |
| JSON, CSV, NDJSON and Arrow of any size, sent while the query runs, compressed on the way | [Response formats](guide/response-formats.md) | `test/python/test_stream_rows.py`, `test/python/test_cache_files_pages.py`, `test/python/test_arrow.py` |
| Lists answered one page at a time, with a `Link` to the next | [Pages](guide/pagination.md) | `quackapi_paginate.test`, `test/python/test_cache_files_pages.py` |
| Answers kept in memory until the data changes, `ETag` and 304 | [Cache](guide/cache.md) | `quackapi_response_cache.test`, `test/python/test_cache_files_pages.py` |
| RFC 9457 problem details, when switched on | [Errors](guide/headers-cookies-redirects.md#errors-as-problemjson) | `quackapi_problem.test` |
| Many rows in one request as Arrow, from pyarrow, pandas, Polars or JavaScript | [Request bodies](guide/request-bodies.md#arrow-many-rows-at-once) | `quackapi_arrow_body.test`, `test/python/test_arrow.py` |
| Secrets from environment variables | [Auth](guide/auth.md#keep-the-secret-out-of-your-sql) | `quackapi_secret_env.test`, `test/python/test_saved_definitions.py` |
| Password hashing | [Auth](guide/auth.md#passwords) | `quackapi_passwords.test` |
| Sign-in by API key and JWT (HS256) | [Auth](guide/auth.md) | `quackapi_auth.test`, `quackapi_auth_edge_cases.test` |
| Sign-in with a name and password, optional sign-in, API keys in the address or a cookie | [Auth](guide/auth.md#user-name-and-password-http-basic) | `quackapi_sign_in.test` |
| API keys that expire, with scopes, quotas and usage; rotating and revoking them | [API keys](guide/api-keys.md) | `quackapi_api_keys.test`, `test/python/test_api_keys.py` |
| Scopes for keys and tokens on routes, groups, streams, GraphQL and table APIs | [API keys](guide/api-keys.md#scopes) | `quackapi_api_keys.test` |
| Tokens from Auth0, Okta, Google, Cognito and similar (RS256, ES256), with issuer and audience checks | [Auth](guide/auth.md#tokens-from-an-identity-provider) | `test/python/test_identity_provider.py`, `quackapi_jwt_provider.test` |
| Browser sign-in through those providers (OpenID Connect), GitHub, or another OAuth 2.0 provider, with a query for who may enter | [Auth](guide/auth.md#signing-in-from-a-browser) | `test/python/test_browser_login.py`, `quackapi_login.test` |
| Browser sessions in a cookie, with an `Origin` check on writes | [Auth](guide/auth.md#your-own-sessions) | `test/python/test_identity_provider.py` |
| One database per tenant, chosen by a claim in the token or the subject of an API key | [Auth](guide/auth.md#one-database-per-tenant) | `test/python/test_tenants.py` |
| `REQUIRE`, groups and middleware on event streams and WebSockets | [Streams](guide/stream.md#who-may-open-a-stream) | `test/python/test_identity_provider.py` |
| Row access and masking policies | [Policies](guide/policies.md) | `quackapi_policy.test` |
| Route groups with a shared prefix and sign-in | [Groups](guide/groups.md) | `quackapi_group.test` |
| A whole API made from a table: list, filter, sort, get, create, replace, update, delete | [Table API](guide/table-api.md) | `quackapi_table_api*.test`, `test/python/test_write_conflicts.py` |
| SQL before and after each request | [Middleware](MIDDLEWARE.md) | `quackapi_middleware.test` |
| Rate limits | [DDL reference](reference/ddl.md) | `quackapi_rate_limit.test` |
| Server-sent events and WebSockets | [Streams](guide/stream.md) | `quackapi_stream.test`, `test/python/test_streams.py`, `test/python/test_web_edge.py` |
| Events from ordinary routes, named events | [Streams](guide/stream.md#events-from-a-route) | `quackapi_events.test` |
| Sending the rest of an API to another running server | [Moving over](guide/from-fastapi.md) | `quackapi_mount.test`, `test/python/test_mount.py` |
| Several servers behind one mount, and WebSockets through it | [Moving over](guide/from-fastapi.md#several-servers-behind-one-mount) | `quackapi_mount.test`, `test/python/test_mount_targets.py` |
| Job queue with retries | [Queues](guide/queue.md) | `quackapi_queue.test` |
| Self-dispatch with values, time limits, lists of steps and trial runs | [Self-dispatch](guide/self-dispatch.md) | `quackapi_selfdispatch*.test`, `test/python/test_self_dispatch_guide.py` |
| Lanes: a rate and a number at once, shared by dispatches, calls and queues | [Self-dispatch](guide/self-dispatch.md#lanes-how-much-at-once) | `quackapi_lanes.test` |
| Queues that run SQL | [Queues](guide/queue.md#queues-that-run-sql) | `quackapi_queue_sql.test` |
| Long requests as background jobs: 202, then status and result | [Background jobs](guide/background-jobs.md) | `test/python/test_background_jobs.py`, `quackapi_async_routes.test` |
| Idempotency keys | [Repeating a request](guide/idempotency.md) | `test/python/test_background_jobs.py`, `quackapi_async_routes.test` |
| Running programs without a shell, with their output line by line (Linux and macOS) | [Running programs](guide/run-programs.md) | `test/python/test_run_programs.py`, `quackapi_run.test` |
| Checking signed webhooks from Stripe, GitHub, Slack and Standard Webhooks | [Webhooks](guide/webhooks.md#receiving) | `test/python/test_webhooks.py`, `quackapi_webhooks.test` |
| Signed outgoing webhooks, retried, refused to internal addresses. Sending over https is not covered by a test | [Webhooks](guide/webhooks.md#sending) | `test/python/test_webhooks.py`, `quackapi_webhooks.test` |
| Routes that also run on a schedule | [Schedules](guide/scheduled-routes.md) | `quackapi_routes.test` |
| Endpoints that run the SQL they are sent | [SQL over HTTP](guide/sql-over-http.md) | `quackapi_exec_route.test`, `quackapi_selfdispatch.test` |
| What a server is doing now, cancelling a request, numbers per route | [Running a server](guide/running-a-server.md) | `quackapi_live.test`, `test/python/test_live_requests.py` |
| Admin page | [The admin page](guide/admin-page.md) | `quackapi_admin.test`, `test/python/test_admin_page.py`, `test/python/test_admin_page_browser.py` |
| Calls to other services: any method, retries, answers passed on while they arrive | [Calling other services](guide/call-other-services.md) | `quackapi_fetch.test`, `quackapi_post_typed_rows.test`, `test_fetch.py` |
| SQL functions from another service's OpenAPI document | [Calling other services](guide/call-other-services.md#sql-functions-from-an-openapi-document) | `quackapi_openapi_macros.test` |
| GraphQL over chosen tables: relations, filters, paging, totals, writes, introspection | [GraphQL](guide/graphql.md) | `quackapi_graphql*.test`, `test/python/test_graphql_spec.py` |
| Routes as GraphQL fields | [GraphQL](guide/graphql.md#routes-as-fields) | `quackapi_graphql_route_fields.test` |
| `/openapi.json`, `/docs`, `/redoc` | [OpenAPI](guide/openapi.md) | `quackapi_api_docs.test` |
| Summaries, tags, limits and body fields in the API description | [OpenAPI](guide/openapi.md) | `quackapi_api_docs.test` |
| The errors of each route and named types in the API description | [OpenAPI](guide/openapi.md#errors) | `quackapi_api_docs_errors.test` |
| Hidden routes, extra OpenAPI, other addresses and assets for the docs pages | [OpenAPI](guide/openapi.md#move-or-change-the-pages) | `quackapi_api_extras.test` |
| CORS per route, trusted hosts, HTTPS redirect, security headers, hidden errors | [Running a server](guide/running-a-server.md#which-sites-and-hosts-may-use-it) | `quackapi_edge.test`, `test/python/test_web_edge.py` |
| Many open streams and slow queries without holding up other requests | [Running a server](guide/running-a-server.md) | `test/python/test_many_connections.py` |
| Running requests, cancelling one, counts per route | [Functions](reference/functions.md) | `quackapi_live.test`, `test/python/test_live_requests.py` |
| The same app in FastAPI and here, asked the same questions | [FastAPI](fastapi-parity.md) | `test/side_by_side/compare.py` |
| Routes as tools for AI assistants (MCP) | [Routes as tools](guide/mcp-tools.md) | `quackapi_mcp.test`, `test/python/test_mcp_tools.py` |
| OAuth sign-in for AI assistants, with an identity provider | [Routes as tools](guide/mcp-tools.md#with-an-identity-provider) | `test/python/test_mcp_sign_in.py` |
| OAuth sign-in for AI assistants without one: quackapi asks for a password or a browser login, and issues the tokens | [Routes as tools](guide/mcp-tools.md#signing-in-with-oauth) | `test/python/test_oauth_server.py`, `quackapi_oauth_server.test` |
| Folders of files under a path, with sign-in, ranges and single-page apps | [Static files](guide/static-files.md) | `quackapi_static.test`, `test/python/test_cache_files_pages.py` |
| CORS | [Functions](reference/functions.md) | `quackapi_edge.test` |
| SQL at server start and stop, and a limit on how long a stop takes | [Hooks](guide/hooks.md) | `quackapi_hooks.test`, `test/python/test_cache_files_pages.py` |
| gzip and zstd | [Compression](guide/compression.md) | `quackapi_compression.test` |
| Stage times, `/metrics`, traces, live tail | [Monitoring](guide/monitoring.md) | `test/python/test_monitoring.py` |
| Which path each handler runs on, and why | [Monitoring](guide/monitoring.md#why-a-route-is-fast-or-slow) | `quackapi_execution_path.test` |
| Request log, recent requests, request ids | [Running a server](guide/running-a-server.md) | `quackapi_access_log.test`, `quackapi_requests_ring.test` |
| Routes, sign-in and the rest kept in the database file | [After a restart](guide/after-a-restart.md) | `quackapi_saved.test`, `quackapi_saved_versions.test`, `test/python/test_saved_definitions.py` |
| Which routes a schema change breaks | [Catching breaking changes](guide/catch-breaking-changes.md) | `quackapi_check.test` |
| Recorded requests, replayed against new code | [Catching breaking changes](guide/catch-breaking-changes.md#record-real-requests) | `quackapi_record.test`, `quackapi_replay.test`, `test/python/test_record_replay.py` |
| Past calls of AI agents, replayed against new code | [`examples/agent-replay`](../examples/agent-replay/README.md) | `test/python/test_example_agent_replay.py` |
| The browser's wait beside the server's time | [`examples/browser-timing`](../examples/browser-timing/README.md) | `test/python/test_example_browser_timing.py`; the browser's side by hand with Chromium |
| Limits on time, size and memory | [Request budgets](RESOURCE_LIMITS.md) | `quackapi_resource_limits.test` |
| Calling a route from SQL, for tests | [`test/README.md`](../test/README.md) | `quackapi_request.test` |
| Reading routes and models out of FastAPI, Rails, Express and Gin code | [Import](from-fastapi.md) | `quackapi_from_x_native.test` |
| SQL files that write a route out as FastAPI and TypeScript | [`quack_to_fastapi`](../bridges/to_fastapi/README.md) | `bridges/to_fastapi/example/test_app.py` |

## Not built

| Missing | What to do today |
|---|---|
| Sign-in with SAML | Sign in at a proxy or another service that issues JWTs |
| HTTPS | Put nginx, Caddy or similar in front |
| GraphQL subscriptions, Relay connections and stored queries | A [stream](guide/stream.md) for live data; `limit` and `after` for pages |
| Sending a Parquet file piece by piece | Use JSON, CSV, NDJSON or Arrow [`WITH (stream := true)`](guide/response-formats.md) |

What is planned next, and what was considered and turned down, is decided in the [roadmap](ROADMAP.md). Older design
notes for some of these are in the [archive](archive/README.md).
