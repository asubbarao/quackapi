# Roadmap

What we are doing to quackapi, in what order, what we decided not to do, and what is done.
The goal: the DuckDB community extension listing, with a rigorous FastAPI comparison as its evidence.

Reviewed at main `e363a3b` on 2026-12-23. Statuses last updated on 2026-12-30 at main `4dcafcc`.

## How to keep this file current

- One row per item. An item keeps its ID for life.
- Change an item's status in the same pull request that does the work, and put the PR number in the row.
- Statuses: `in progress`, `next` (ready to start), `blocked` (says on what), `needs alok` (a decision or an
  action outside this repository), `done`, `not doing`.
- A new idea goes in as a row with a reason. A rejected idea moves to [Not doing](#not-doing) with the
  measurement or reason that rejected it, so nobody tries it again.
- Numbers do not live here. They live in the results of the testing rig ([bench-runner](https://github.com/asubbarao/bench-runner) with the setup in `bench/`), which is the only source for any
  speed claim.

## The short version

1. The speed work was many small pull requests because each fixed one cost in the same place:
   `QuackapiHttpServer::HandleRequest` is one function of about 1,980 lines in a 5,860-line file
   (`src/quackapi_server.cpp:3821`). Every speed and bug fix edits it, so they conflict. They became one pull
   request (87, merged). PR 102 has since split that function into stages (R1).
2. The evidence is being made publishable: 100 paired repeats per test, a richer data set, wider HTTP coverage.
3. Features come in two groups. Those that stay out of `HandleRequest` can be built now, in parallel (wave 1).
   Those that add a step to request handling wait for the split, then run in parallel, one per stage (wave 3).
4. The aim alok set on 2026-12-23: nobody should have a reason not to use quackapi over FastAPI other than not
   knowing it. The reasons that exist today are listed under [Features](#features), each as an item.

## Build order for the next 24 hours

Sizes are estimates of one agent's time: S is under 2 hours, M is 2 to 6, L is more than 6.

| Wave | When | Items | In parallel? |
|------|------|-------|--------------|
| 0 | Done, apart from T1n to T1r | S2, T1, T5, I1 to I3, B1, R0; PRs 75 and 88 from S1 | Yes |
| 1 | Done | F1, F2, F3, F4, F5, F17 | Yes. None of them edits `HandleRequest`. F1, F2 and F4 add `CREATE` clauses in the files R0 rewrites, so whichever merges second resolves the conflict; they get easier after R0. |
| 2 | Done, PR 102 | R1 | No. It is the only change allowed in `src/quackapi_server.cpp` while it runs. |
| 3 | Now. F8, R2, R3, I4 and I5 are done | F6, F7, F8, F9, F10, F11, F12, R2, R3, I4, I5 | Yes. After R1 each lands in its own stage. |
| 4 | When their dependencies are on main | F13, F15, F16, F18 | Yes |
| 5 | Last | T4, the final 100-repeat run on the final build, P1 release, P2 | In that order |

If time runs short, cut from the bottom of wave 4 upward. Do not cut wave 5: a feature that is not in a release
and not in the measured build does not count for the listing.

## In progress

Judge the result against the "done when" column; do not start a second copy.

| ID | Item | PRs | Done when |
|----|------|-----|-----------|
| S1 | One combined speed change | 75, 87, 88 and 103, all merged (87 replaces 79, 80, 83, 84); done | All SQL and socket tests pass, and the rig shows each route against FastAPI before and after |
| S2 | Testing rig, wider HTTP coverage, 100 paired repeats | 82, merged (85 went into it) | The rig is on main, covers [HTTP coverage](#http-coverage), and one full run is saved as Parquet with median, spread and a 95% range per test |
| S4 | Open bugs | 78 and 86, both merged; done | Every fix has a test that failed before it |
| S5 | Benchmark dashboard | 82, merged | It reads the rig's Parquet and nothing else, and marks partial runs as partial |
| T1 | A richer data set | PR 82, merged; T1n to T1r are left | See [The data set](#the-data-set) |
| T5 | Sanitizer builds and an HTTP fuzzer | 90; done | A nightly job runs the tests under ASan and TSan, and fuzz targets cover the JSON body, route matching and query string parsers |
| I1 to I3 | Requests running now, cancel by ID, rolling numbers per route, saturation | 92; done | `quackapi_active_requests()`, per-route rate, errors, p50 and p99 kept as counters, and busy workers, waiting and rejected requests in `quackapi_servers()` |
| D1 to D3, E1, P1 | README rewrite, old claims and stale docs removed, example app, changelog | 91 | Install, two routes and `curl` come first; each fact has one home; the example is the application the rig measures |
| B1 | Compare with FastAPI beyond speed, and close the gaps | 99; done | The comparison is [docs/fastapi-parity.md](fastapi-parity.md), made by `test/side_by_side/compare.py`, which CI runs |
| R0 | Make the code smaller, with no behaviour change | 101; done | One PR: the nine DDL nouns stop copying their fields by hand four times (`CREATE ROUTE` has 23 numbered slots, and a missed edit is silent); one helper for the dozen inspection functions; one quoted-string reader, one duration parser and one `WITH (key = value)` loop where there are eight, three and three; `quackapi_post` and `quackapi_get` no longer duplicated in scalar and table form; one find, replace and drop in the registry; dead declarations removed |

## Features

Each row is a reason someone could give today for choosing FastAPI, or something FastAPI cannot do at all.

### Wave 1: built

| ID | Item | Value | Size | Touches |
|----|------|-------|------|---------|
| F1 | JWT with RS256 and ES256, keys from a JWKS URL. Also a SQL function that signs a token with a scheme's own secret (a login route needs it), and reading the token from a cookie with an `Origin` check on writes (browser sessions, and sign-in for EventSource and WebSocket clients) | Today only HS256 works, so tokens from Auth0, Okta, Google or Cognito cannot be verified. This blocks most real deployments. Done, PR 96. | M | `src/quackapi_auth.cpp`; mbedtls is already linked |
| F2 | `CREATE API FOR TABLE` with full CRUD | Today it makes GET list and GET by key. Add POST, PUT, PATCH, DELETE, filters, sort and keyset paging, all in OpenAPI. One statement for a whole API is the clearest thing FastAPI cannot do. Done, PR 98. | M | `src/quackapi_table_api.cpp` |
| F3 | Routes survive a restart | Routes, auth schemes, groups and streams live in memory; the README says "Re-run DDL after reopen". Save them in the database file and restore them with `quackapi_serve(restore := true)` or `quackapi_restore()`. Not on `LOAD`: a database file can come from someone else, and its saved routes are SQL that would run on request. Done, PR 94. | M | registry and DDL files |
| F4 | Auth and middleware on streams and WebSockets | A stream has no `REQUIRE` today, so it is open to anyone who can reach the port. Done, PR 96. | S to M | `src/quackapi_stream.cpp`, `HandleWebSocket` |
| F17 | Write routes in a database that has a row policy | Reported while testing PR 96: once any row policy exists, every handler and middleware that is not a single `SELECT` is refused, even on tables with no policy. So one policy stops all write routes. Done when the refusal applies only to statements that touch a table with a policy, with a test. Done, PR 100, which also closes six ways past a policy. | M | `src/quackapi_policy.cpp` |
| F5 | Docker image and one-command start | `docker run … app.sql` is how most people will try it. Built and tested by CI. Done, PR 93. Publishing to ghcr.io on tags is written and switched off; turning it on needs alok. | S | packaging only |

### Wave 3: after the split (R1)

| ID | Item | Value | Size | Depends on |
|----|------|-------|------|------------|
| F6 | Response cache: `CACHE TTL`, `ETag`, `If-None-Match` and 304 | A cached aggregate costs no query. FastAPI has none built in. `quackapi_cache()` lists it and `quackapi_clear_cache()` empties it. Done, PR 112. Stale answers are noticed by commits to the database, so `CACHE` needs no TTL. | M | R1 |
| F7 | Stream large JSON results | A JSON response is built whole in memory, capped at 16 MiB by default. B1 does this for CSV and NDJSON; this extends it to the default JSON array, which is what most routes return. Done, PR 112, compressed on the way. | S to M | B1's streaming, R1 |
| F8 | Show which path each route runs on | Routes now take one of several paths (no planner, index lookup, Postgres direct, general), each with rules. `quackapi_routes()` should say which one a route gets and why it missed a faster one. Otherwise a small edit to a handler silently costs 5x. Done, PR 107: columns `execution_path` and `execution_path_reason`. | S to M | S1, R1 |
| F9 | Errors as RFC 9457 `application/problem+json`, as an option | FastAPI's 422 shape stays the default. Done, PR 112. | S | R1 |
| F10 | Static files under a URL prefix, with ranges and download names | Today only one `static_dir` at the root. Done, PR 112, with sign-in, groups and single-page apps. | S | R1 |
| F11 | Start and stop hooks, and a drain time on stop | FastAPI's lifespan. PR 88 already finishes running requests. Done, PR 112. | S | 88 |
| F12 | Paging in the DDL: `PAGINATE` with keyset and a `Link` header | Today it is a recipe to copy. Done, PR 112. | S | R1 |
| R2 | Time per stage in `quackapi_requests()` | Only SQL prepare and execute were timed. Done, PR 107: nine stages that add up to the request. | S | R1 |
| I4 | Live tail of finished requests over server-sent events | See requests as they finish. Done, PR 107: `quackapi_requests(after := $last_id)` in an ordinary `CREATE STREAM`. | S | I1 |
| I5 | `/metrics` in Prometheus text format | The counters from I2 and I3 in the format operators ask for first. Done, PR 107: `quackapi_metrics_text()` in an ordinary route, so it takes `REQUIRE`. | S | 92 |

### Wave 4

| ID | Item | Value | Size | Depends on |
|----|------|-------|------|------------|
| F13 | Browser login with an identity provider: OIDC code flow | F1 already gives cookie sessions and the `Origin` check; this adds the redirect, callback and token exchange. Done, PR 96. Not included: SAML. OAuth2 providers without OpenID Connect, such as GitHub, came with C5. | M | F1 |
| F18 | HTTPS through a proxy | `trusted_proxies` gives rate limits and logs the visitor's address, and `/openapi.json` uses a relative URL so `/docs` works over https. Replaces F14. Done, PR 97, which makes small edits in `src/quackapi_server.cpp` on top of 87; R1 should expect them. | S | 87 |
| F15 | Export traces as OpenTelemetry | Trace and span IDs are already recorded per request. Done, PR 107: `otlp_endpoint` on `quackapi_serve`, and `quackapi_spans()`. Left out: gRPC and protobuf, and spans for calls a handler makes. | M | I1 |
| F16 | Serve routes as MCP tools | The OpenAPI description already has what a tool needs. `duckdb_mcp` does not cover it: by its docs it runs a separate server with one shared token, so quackapi's auth and row policies never apply. Done, PR 95. Includes OAuth sign-in for hosted assistants. Left out: resources and prompts. | M | none |

### Net new: each row is one pull request

These went beyond FastAPI when they were planned. All are on main except A2.

| ID | Item | Value | Size | Depends on |
|----|------|-------|------|------------|
| A1 | Arrow both ways: streamed answers, and `BODY ARROW` with `quackapi_body()` | `INSERT INTO t SELECT * FROM quackapi_body()` loads an upload in one statement. Done, PR 109. | M | F7's streaming |
| A2 | Parquet, CSV and NDJSON request bodies through `quackapi_body()` | Done as part of [C3](#next-features-routes-that-do-more-than-a-query). | M | A1 |
| G1 | GraphQL over tables and routes. Done. | Related rows, filters, paging, totals, groups, writes and introspection, read by one SQL statement per query. [Guide](guide/graphql.md). What was left out is [below](#left-out-of-graphql). | L | none |
| N1 | Handlers with several statements in one transaction. Built (99): [`AS $$ …; … $$`](guide/routes-and-params.md#several-statements-in-one-route). | A handler is one statement, and DuckDB has no data-modifying CTEs, so "insert an order and its lines" cannot be one route. In FastAPI that is ordinary code. Check first what an exec route already does with several statements. | M | R1 |
| N2 | API key lifecycle and usage. Done, PR 111. | Keys can only be added. Add expiry, scopes, revoke, rotate and a listing; quotas per key per day or month; and a usage table per key and route. FastAPI needs three add-ons for this. Here usage is a table anyone can query. | M | none |
| N3 | Idempotency keys and signed webhooks. Done. | `IDEMPOTENT` on a route: a repeated `Idempotency-Key` gets the stored answer, not a second insert. `CREATE AUTH … HMAC` checks Stripe- and GitHub-style signatures on incoming webhooks. Outgoing webhooks are signed and retried through the existing queue. | M | none |
| N4 | A declared answer type, checked when the route is created. Built (99): [`RETURNS`](guide/response-formats.md#promise-the-columns-of-an-answer). CI checks the code that the writers made for one example, not the writing itself. | FastAPI's `response_model`, but checked at `CREATE` time, not on each request: `RETURNS (id INTEGER, name VARCHAR)` fails if the handler's columns differ. OpenAPI uses it. Also run the `quack_to_fastapi` and TypeScript writers in CI, which they are not today. | S to M | none |
| N5 | Which routes a schema change breaks. Done, PR 105. | `quackapi_route_dependencies()` lists the tables and columns each route reads. `quackapi_check()` plans every route again against the current catalog and lists the broken ones, so a migration can be tested before it ships. Only the database can know this. | S to M | none |
| N6 | Record and replay. Done, PR 105. | The request log can already be a table. Add opt-in body capture with redaction, and `quackapi_replay()` to run recorded requests against the current routes and report answers that changed. A regression test made from real traffic. | M | none |
| N7 | Long requests as jobs. Done. | `ASYNC` on a route: answer 202 with a job id at once, run the handler on the existing queue, and serve status and result at `/jobs/:id`. FastAPI needs Celery. | S to M | none |
| N8 | Admin page. Done, PR 92. | A built-in page, behind auth, with routes, requests running now, rates and errors per route, the log, and queue depth. It reads the same table functions anyone can query. FastAPI has none. | M | 92 |
| N9 | Per-route CORS, trusted hosts and security headers. Built (99): [which sites and hosts](guide/running-a-server.md#which-sites-and-hosts-may-use-it). | CORS is one setting for the whole server. Add it per route and group, a `Host` allowlist, and a preset for HSTS, `nosniff` and frame headers. FastAPI ships these as middleware. | S | 97 |
| N10 | One database per tenant | Each request already has its own connection. Pick the attached database from a JWT claim, so tenants are separate files. Done, PR 110. API keys came later. Not included: attaching a tenant's file on its first request. | M | F1 |
| N11 | Self-dispatch for real work. Done, PR 154. | Values, time limits, lists of steps on one connection, trial runs that roll back, lanes that keep to a server's rate limit, and queues that run SQL ten at a time. [Guide](guide/self-dispatch.md). Left out: retrying a failed statement by itself (the plan table in the guide does it) and a word for interleaving (`ORDER BY` does it). | L | N7 |
| T6 | SQLite, MySQL and Parquet files in the rig | Done, PR 106: the same routes and data behind both servers, answers checked, with a guide page. How each compares with FastAPI is in the [results](../bench/RESULTS.md). Small MySQL queries are the weak spot: DuckDB's extension prepares, executes and closes a statement for each request, and asyncmy sends one query. | S to M each | 82 |

### Left out of GraphQL

| Not built | Why |
|-----------|-----|
| Subscriptions | DuckDB does not say when a row changes, so each one would be a query run on a timer. [`CREATE STREAM`](guide/stream.md) does that openly, with event streams and WebSockets. Strawberry has them. |
| Relay connections (`edges`, `node`, `cursor`) | They wrap every row in two more objects, for clients that use Relay. `limit` and `after` page by key without them. |
| Stored queries, and batches in one request | They save bytes on the wire. A query you want to fix in advance is a [route](guide/graphql.md#routes-as-fields), and that can be a field. |
| Writing related rows inside one `input` | Several mutations in one request already share a transaction. |
| Types for `STRUCT`, `LIST` and `MAP` columns | They are `JSON`. Types for them would need names that nobody chose. |
| Tables outside the schema `main` | A view in `main` does it. |
| Federation | It joins the schemas of several services behind a gateway. Nobody has asked. |

## Next features: routes that do more than a query

Chosen on 2026-12-30, at main `4dcafcc`, after trying what a handler can do today with a shell command, another server and a
posted body. All of it works with the `shellfs` extension and `quackapi_post`, and three things are wrong with it:

- A value from the request becomes part of a shell command: `/host/:h` with `read_text('echo ' || $h || ' |')` runs
  `id` when asked for `/host/$(id)`.
- A command outlives its request: after a 504 at 1 second, `sleep 5` was still running.
- The command and its error text go to the client, and its exit code and stderr cannot be read.

Self-dispatch, lanes (shared rate and concurrency limits) and queues that run their own SQL were built at the same time:
[N11](#net-new-each-row-is-one-pull-request).

| ID | Item | Why | Size | Status |
|----|------|-----|------|--------|
| C1 | Run a program from a handler: `quackapi_run(['git', 'log', …], stdin := $body)`, and its output line by line while it runs | A list of arguments and no shell, so no value can become a command. Off until the operator names the programs. Stopped with its request. Exit code, stdout and stderr come back as columns. | M | done, PR 154 |
| C2 | Call another server with any method, try again when it is busy, and pass its answer on while it arrives | Only GET and POST existed, and an LLM's answer could not be passed on as it was written, which is the most common AI route there is. Built: `quackapi_fetch`, `quackapi_fetch_events` and `quackapi_fetch_lines` ([guide](guide/call-other-services.md)). Streaming takes `http://` only, because DuckDB's HTTP client gives an answer when it is complete. | M | done, PR 154 |
| C3 | Uploads kept on disk, and Parquet, CSV and NDJSON bodies through `quackapi_body()` (this is A2) | A body is held in memory, so a 2 GB video needs 2 GB. With C1, an upload can go straight to a program such as `ffmpeg`. | L | done, PR 154 |
| C4 | Reload the API when its SQL file changes | `fastapi dev` does it. Here definitions follow a transaction, so a file with a mistake can leave the running API as it was, and no connection drops. [Guide](guide/reload.md) | M | done, PR 154 |
| C5 | Sign-in with GitHub, and other OAuth2 providers without OpenID Connect | `CREATE LOGIN … (PROVIDER github, …)`, or the provider's addresses and the member that holds the user's ID. `ALLOW ( SELECT … )` says who may enter, also with OpenID Connect. | S to M | done, PR 154 |
| C6 | Sign-in for AI assistants without an identity provider | `CREATE AUTH … AS OAUTH SERVER ( ISSUER …, USERS … )`: quackapi signs the user in with a password or a `CREATE LOGIN`, asks for consent, and issues short tokens for its own `/mcp`. Not included: several processes that share grants, and assistants whose redirect address is a scheme of their own. | M | done, PR 154 |
| C7 | SQL functions from another service's OpenAPI document | Point at the document and call `github.repos_get('duckdb', 'duckdb')` in any handler or query. The reverse of what quackapi does for its own routes. Built as `quackapi_openapi_macros` ([guide](guide/call-other-services.md#sql-functions-from-an-openapi-document)). | M | done, PR 154 |
| C8 | One mount in front of several servers | Share requests between them, skip one that is down, try the next. For moving from FastAPI with more than one worker machine. WebSockets pass through a mount too. No sticky sessions: they would tie a client to a server that can go away. | M | done, PR 154 |

## Refactor, release and upstream

| ID | Item | Status | Why, and done when |
|----|------|--------|--------------------|
| R1 | Split `HandleRequest` into stages | done, PR 102 | One function does CORS, health, static files, route matching, auth, policy, body parsing, binding, execution, encoding, compression and logging. Done when each is a function taking one request context, no behaviour changes, every test passes unchanged, and the rig shows no route slower. Size L. |
| R3 | Per-request waste and duplication around request handling | done, PR 154 | Three of the four parts were already gone: API-key auth (with N2), `SplitPath` and the response-mode rule (each exists once, and the OpenAPI code uses it), and the GraphQL mount, which checks access and answers errors in one place. Done now: a request asks whether middleware applies without copying the definitions; one function each for the answer that middleware leaves, for watching the client's connection and for whether CORS is answered here; SQL-built answers use the shared content types. A small GET runs 0.5% fewer instructions, too little to see in its time, and the API-key route is no slower. Left out because it does not pay: middleware that does run still copies its definitions, which is nothing beside preparing its SQL. Left for whoever next changes request bodies: the log line of a streamed answer from a mount keeps a copy of the whole request, body included. |
| T3 | Run the rig's answer tests in CI | done | `bench/check_answers.sh` asks quackapi and FastAPI every request of the benchmark once, 197 of them, and fails if an answer differs. MySQL and the ten million rows are left out. |
| T7 | Fail a pull request that makes a route slower | done | `bench/check_speed.sh` runs seven tests on the pull request's build and on main's, side by side on one machine, and fails if a whole 95% range is more than 3% below main. Tried with the build of 26 December against 0.4.0: it failed on two of three tests, as it should. Small slowdowns and the other databases are not covered. |
| D4 | Retire the old harness | done | The first harness (`bench/run.sh`, k6) is gone. Its fan-out and LLM gateway routes are tests now, in `bench/setup_upstream.sql`. `bench/arrow/` stays: the two servers write different Arrow bytes for the same rows, so comparing answers byte for byte would fail. |
| T4 | A machine fit for published numbers | needs alok | Four-core results are preliminary. Published numbers need at least 8 dedicated cores, so server, load generator, runner and Postgres each have their own. |
| P1 | Release | done, 0.4.0, PR 154 | 0.3.0 (`a5da62e`) was merged in the community repository on 2026-12-28, but its build for `linux_arm64` failed in `quackapi_outbound_binary_timeout.test` (200 instead of 504, mended by PR 157), so nothing was published and `INSTALL` still gives 0.2.1 (`01a72e2`). 0.4.0 adds programs, calls to other services, uploads on disk, reload, sign-in for assistants and self-dispatch lanes. Checked on DuckDB 2.0.0 and 2.0.1, which the community repository builds with. |
| P2 | Submit 0.4.1 to duckdb/community-extensions | needs alok | Copy `description.yml` over the one there, with the newest commit of `main` as `ref`, and open the pull request. After the merge, look at the run "Community Extension Build" on its `main`: the builds of 0.2.2 and 0.3.0 failed there after a green pull request. |
| U1 | DuckDB's `postgres` extension sends Parse, Describe and Execute as three round trips, then `DISCARD ALL` | needs alok | What is left of the Postgres gap. The fix belongs in duckdb-postgres. |
| U2 | Report the DuckDB lost-update bug | needs alok | A reproduction exists. It is a report to another project. |

## The data set

The data and its tests are in `bench/`: `seed_rich.sql`, `seed_big.sql` and `seed_writable.sql` build it, `setup_data.sql`
declares the tests, and the README says what each table is for. Every test compares quackapi's answer with FastAPI's.
Adding one is a table, a route on both servers and a row in `data_tests`.

| ID | Addition | Status | What it tests, and what it found |
|----|----------|--------|----------------------------------|
| T1a | NULLs in every column type | done, PR 82 | The two sides agree |
| T1b | Dates, times with and without zone, DECIMAL, UUID, HUGEINT, BLOB, extreme values | done, PR 82 | Found timestamps that were not RFC 3339; fixed since. Money is sent as text and bytes as base64, by both sides |
| T1c | Nested values: STRUCT, LIST, MAP, JSON, ENUM | done, PR 82 | Found MAP and JSON columns sent as strings; same fix as T1b |
| T1d | 50 columns | done, PR 82 | Cost per column, not per row. On DuckDB, one of the routes where quackapi is level with FastAPI and not ahead |
| T1e | Text: long strings, escapes, emoji, right-to-left, control characters | done, PR 82 | The two sides agree, also on counting an emoji as one character in a length limit |
| T1f | Skewed keys (Zipf) | done, PR 82 | Uniform keys flatter no one here: skew helps both sides |
| T1g | 10 million rows, 800 MB, for a server with 512 MB of memory | done, PR 82 | Lookups that reach the disk |
| T1h | A join, as a page of 20 rows and as a total over 100,000 | done, PR 82 | The case for running the API in the database |
| T1i | Answers from 120 bytes to 12 MB on one route | done, PR 82 | The larger the answer, the larger quackapi's lead. On Postgres, PR 87 moves the point where quackapi gets ahead from about 100 KB down to about 12 KB |
| T1j | Insert, update, delete, 1,000 rows in one request, hot rows, and lookups while others write | done, PR 82 | FastAPI has one process here. Found that a bad row in a batch was not named; same fix as T1b. The tables are put back before each repeat, or the faster server would run out of rows to delete |
| T1k | A search page with optional filters | done, PR 82 | One SQL statement has to serve every combination of filters |
| T1l | Lists of 384 numbers | done, PR 82 | Half of the time goes on writing the numbers |
| T1m | A lookup while a heavy report runs | done, PR 82 | Whether one slow route holds up the others |
| T1n | The best handler count for the `duckdb writable` and `duckdb big` servers | next | All use 32 now. The tuning run covers only the read-only servers |
| T1o | Count what was written: rows in the table against answers of 201, also after `kill -9` | partly done, PR 106 | The rig now reads back an insert and a delete on DuckDB and SQLite. Left: comparing row counts after a load, and `kill -9`. Checked by hand once: 4,138 inserts confirmed, 4,139 in the file |
| T1p | Lookups in the big table while a report reads all of it | after T1n | The report pushes the lookups' pages out of memory. T1m fits in memory and cannot show this |
| T1q | Writes on MySQL | after T1n | PR 106 covers only reads there |
| T1r | The best handler count for the SQLite, MySQL and Parquet servers | with T1n | 8, 32 and 8 now, none of them measured |

## HTTP coverage

The rig's 13 speed tests are GET and POST, JSON, keep-alive. Its 10 answer tests check status codes for auth and
validation. `test/side_by_side/` and the SQL tests check quackapi's answers more widely.
S2 is complete when the rig has, on both servers:

- Methods: PUT, PATCH, DELETE, HEAD, OPTIONS, and a CORS preflight.
- Failures: 404, 405, 413 for a body over the limit, 415, 503 when overloaded, and a handler that times out.
- Parameters: headers, cookies, repeated query parameters, percent-encoded paths.
- Bodies: form, multipart upload, a 1 MB JSON body, an empty body.
- Auth: a JWT, valid, expired and malformed.
- Transfer: gzip and zstd, a static file, a streamed response, server-sent events, a WebSocket.
- Connections: new connection per request (present), pipelined requests, a slow client, a client that
  disconnects mid-response, more connections than handlers (present at 256).
- Load: a fixed arrival rate on every route, not only the point lookup, because latency under an open load is the
  figure an operator plans with.

Where FastAPI has no equivalent, record that as a row. Do not drop the test.

## Not doing

| Idea | Why not |
|------|---------|
| Rewrite hot paths in Rust | Measured. quackapi's own code is 0.6% to 3.6% of a request's instructions; the rest is DuckDB and the allocator. A Rust JSON writer built into quackapi was within 4% of the C++ one. |
| Cache prepared statements or connections to save planning | DuckDB 2.0 plans again every time a statement reads a table. An earlier thread-local connection also crashed at shutdown. |
| Turn off optimizer passes per route | A one-row lookup got 1.4x faster and a 20-row list 2x slower. |
| Run optimizer extensions inside the direct path | Building DuckDB's optimizer per request costs about a third of throughput. |
| A per-thread allocator inside the extension | 1% to 7%. Setting the allocator from outside gives 15% to 25% and is documented (PR 87). |
| A built-in limit on busy handlers | It would throttle handlers that are only waiting on Postgres. |
| Change DuckDB's `threads` for users | 5% on small routes; a heavy query becomes 3x slower with one thread. |
| `pg_pool_enable_thread_local_cache`, `late_materialization_max_rows = 0` | Both measured slower. |
| An official TechEmpower entry | The project has stopped taking them. We use its route shapes. |
| The rig on macOS or Windows | It needs `perf`, `taskset` and core pinning. Numbers come from Linux; the extension itself is tested on all three in CI. |
| F14: TLS in the server | DuckDB's bundled mbedtls is cryptography only, with no TLS code, so httplib cannot use it. A private copy adds 0.6 MB (mbedtls) or 5.1 MB (OpenSSL), and every security fix in it would need a quackapi release; mbedtls 3.6 support ends in March 2027. HTTPS comes from a proxy: `docs/guide/https.md` has tested Caddy and nginx configurations (F18). |
| HTTP/2 | The vendored httplib server has none, and uvicorn has none either, so it is not a reason to pick FastAPI. A proxy gives it to both. |
| Running Python validators from imported Pydantic models | It needs a Python runtime in the server. `quack_from_fastapi` reports them as unsupported; keep that boundary explicit. |
| An Arrow Flight server | It needs gRPC, a second server and port in the process, and its own way to log in, while auth, row policies, rate limits and proxies all work on HTTP here. Routes stream and accept Arrow IPC over HTTP, which the same clients read. DuckDB extensions for Flight exist, but they are clients. |
| Many concurrent writers to one DuckDB file | DuckDB has one writer per file. Say so plainly in the docs and measure write routes against Postgres. |
| A stream that fires when a table changes | DuckDB has no triggers or notifications. A stream that polls with `last_id` already does this, and is documented. |
| Server-side HTML templates in quackapi itself | The `tera` extension does it, and a route returns HTML from a column named `html`. |
| WebAssembly, Windows arm64 | No server sockets on wasm; no CI builder for the other. |
| Speed tests on shared CI runners | Timing there is noise. Only answer tests go in CI (T3). |
| Parquet files over S3 or HTTP in the rig | On one machine there is no real network delay, and that delay is most of the cost. |
| TPC-H, taxi trips or another public data set | They measure DuckDB, not the server in front of it, and need a download. The rig's own tables already cover joins, skew and size. |
| 100 million rows or more | 10 million already reach the disk. More rows would measure the disk. |
| Lookups after a long run of updates | Tried by hand: after 30,000 and 62,000 updates without a restart, lookups ran at 3,397 and 2,354 requests/s, against 2,085 and 2,790 before. That is noise, not a trend. |
| A shell in a route by default | `quackapi_run` takes a list of arguments and runs only programs that the operator named (C1). Pipes and globs need a shell; `shellfs` has one for commands without request values. |
| TLS to the servers behind a mount | It needs a TLS client in quackapi, see F14. A proxy next to it does it. |
| Suggestions for slow routes | `quackapi_routes()` already says why a route is slow (F8). Turning that into changes belongs to the improvement loops, which are SQL on top. |

## Done

| What | PR |
|------|----|
| A repeat request plans its handler once; handlers that read no table skip DuckDB's planner | 74 |
| Responses written straight from column vectors; JSON bodies read without extra queries | 77 |
| The fast path stays on when the Postgres extension is loaded | 81 |
| Self-dispatch nesting is bounded | 76 |
| Profiling mode for the rig: flame graphs and CPU per request by layer | 85 |
| Invalid OpenAPI defaults, silent port sharing, 500s on write conflicts | 78 |
| HTTP conformance suite, 93 cases against real sockets, in CI (since removed: the SQL tests and `test/side_by_side/` check the same) | earlier |
| One combined speed change: each kind of request takes a path that does only its own work | 87 |
| An interrupted self-dispatch no longer aborts the process at close | 86 |
| D1 to D3, E1: README rewritten, unreproducible claims and stale docs removed, an example app, a changelog | 91 |
