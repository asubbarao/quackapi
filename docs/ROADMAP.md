# Roadmap

What we are doing to quackapi, in what order, what we decided not to do, and what is done.
The goal: the DuckDB community extension listing, with a rigorous FastAPI comparison as its evidence.

Reviewed at main `e363a3b` on 2026-12-23.

## How to keep this file current

- One row per item. An item keeps its ID for life.
- Change an item's status in the same pull request that does the work, and put the PR number in the row.
- Statuses: `in progress`, `next` (ready to start), `blocked` (says on what), `needs alok` (a decision or an
  action outside this repository), `done`, `not doing`.
- A new idea goes in as a row with a reason. A rejected idea moves to [Not doing](#not-doing) with the
  measurement or reason that rejected it, so nobody tries it again.
- Numbers do not live here. They live in the testing rig's tables (`bench/rig/`), which is the only source for any
  speed claim.

## The short version

1. The speed work was many small pull requests because each fixed one cost in the same place:
   `QuackapiHttpServer::HandleRequest` is one function of about 1,980 lines in a 5,860-line file
   (`src/quackapi_server.cpp:3821`). Every speed and bug fix edits it, so they conflict. They are being combined
   into one change (S1). The larger refactor is to split that function into stages (R1), after S1 lands.
2. The evidence is not publishable yet. The numbers are from a four-core cloud machine, the data set is two
   narrow tables, and `bench/README.md` still opens with a table that cannot be reproduced.
3. A first-time reader meets a detour about `json_schema` repositories before the five-line example, an
   867-line README, and two FastAPI parity documents that disagree on the count.
4. Live introspection covers finished requests well and running requests not at all.
5. The registry pin is 56 commits behind main, from 2026-10-27. None of the speed work is installable.

## In progress

Other work is already on these. Judge the result against the "done when" column; do not start a second copy.

| ID | Item | PRs | Done when |
|----|------|-----|-----------|
| S1 | Combine the speed pull requests into one change | 75, 79, 80, 83, 84, 87 (74, 77, 81 merged) | One PR, all SQL and socket tests pass, and the rig shows each route against FastAPI before and after |
| S2 | Testing rig, wider HTTP coverage, full comparison | 82 | The rig is on main, covers the list in T2, and one full run is saved as Parquet |
| S3 | Profiling mode and a live view | 85 | A flame graph and CPU per request by layer for any rig test, from one query |
| S4 | Open bugs | 78 (merged), 86 | Every fix has a test that failed before it |
| S5 | Benchmark dashboard | none yet | It reads the rig's Parquet and nothing else |

## Next, in order

### 1. Make the evidence publishable

| ID | Item | Status | Why, and done when |
|----|------|--------|--------------------|
| D1 | Remove the claims that cannot be reproduced | next | `bench/README.md` opens with a 2026-07-24 table (2x to 13x faster) whose raw data is gone and that used a removed Postgres path. The same file says "slaughter FastAPI". A reviewer who reruns it loses trust in everything else. Done when the file states only what the rig measured, with the run it came from. |
| T1 | A richer data set | next, stacks on 82 | See [The data set](#the-data-set). |
| T2 | HTTP coverage in the rig | in progress under S2 | See [HTTP coverage](#http-coverage). |
| T4 | A machine fit for published numbers | needs alok | The rig's README says to treat four-core results as preliminary. Published numbers need at least 8 dedicated cores, so server, load generator, runner and Postgres each have their own. Done when one full run from that machine is saved. |
| D4 | Retire the old harness | blocked on S2 | `bench/run.sh`, the k6 scenarios and `bench/fastapi_app.py` are a second harness with different routes. Two harnesses give two answers. Move the fan-out and LLM gateway scenarios into the rig as tests, then delete the rest. |
| T3 | Run the rig's answer tests in CI | blocked on 82 | The `answer` tests compare quackapi's responses with FastAPI's and need no stable timing, so they can run on every pull request. Speed tests stay off shared CI runners, where timing is noise. |

### 2. Make the first five minutes good

| ID | Item | Status | Why, and done when |
|----|------|--------|--------------------|
| D2 | Rewrite the top of the README | next | The quickstart opens with 12 lines about registering a `json_schema` repository, which the hello example does not use. Done when install, two routes, `curl` and the answer come first, then one measured comparison table from the rig, then "when not to use this". Reference material moves to `docs/reference/`, which already exists. |
| D3 | Clear out stale and duplicate docs | next | `docs/FASTAPI_PARITY.md` and `docs/fastapi-parity.md` both exist (one says 89 of 89; the suite now has 93 cases). `docs/REVIEW_2026_09_07.md`, `bench/REVIEW_2026_09_07.md`, `bench/FINAL_SMOKE_2026_09_07.md`, `docs/SUPERIORITY_ORDER.md` and `docs/gemini-ext-catalog-map.md` are dated working notes that the README links as documentation. Done when each fact has one home and dated notes are deleted or under `docs/archive/`. |
| E1 | One example application that runs | next | `examples/` has three single-feature files. Done when one example has tables, auth, a validated POST, a list and an aggregate, starts with one command, and is the same application the rig measures. |
| P1 | Changelog and release | next for the changelog; the release is blocked on S1 | There is no changelog, and `description.yml` pins `d5c0e67` (2026-10-27), 56 commits behind main. Done when `CHANGELOG.md` exists, the version is raised, and the pin names a commit that has the speed work. |
| P2 | Submit the new pin to duckdb/community-extensions | needs alok | This is a pull request in another organisation's repository. |

### 3. Make the code easier to change

| ID | Item | Status | Why, and done when |
|----|------|--------|--------------------|
| R1 | Split `HandleRequest` into stages | blocked on S1 | One function does CORS, health, static files, route matching, auth, policy, body parsing, binding, execution, encoding, compression and logging. Done when each is a function taking one request context, no behaviour changes, every test passes unchanged, and the rig shows no route slower. Do it as one PR straight after S1, while nothing else is open against the file. |
| R2 | Record time per stage | blocked on R1 | With stages, each can be timed. This feeds I2. |
| T5 | Sanitizer and fuzz jobs | next | CI has no ASan, TSan or UBSan job and no fuzzing. Recent bugs were of the kind these find: a deadlock at start-up (PR 75), an abort at close (PR 86), a crash at shutdown from a thread-local connection. The hand-written parsers (`TryExtractFlatJsonObject`, route matching, query strings) take bytes from the network. Done when a nightly job runs the SQL and socket tests under ASan and TSan and a fuzz target covers the three parsers. |

### 4. See inside a running server

Today: `quackapi_requests()` (finished requests, in a ring), `quackapi_telemetry_status()`, `/healthz`,
`quackapi_servers()`, and DuckDB's log (`QUERY_LOGGING.md`). All of it describes the past.

| ID | Item | Status | Why, and done when |
|----|------|--------|--------------------|
| I1 | Requests running now | next, agree the split with S3 first | Nothing shows what a server is doing at this moment. Done when `quackapi_active_requests()` returns one row per request in flight (route, age, stage, SQL, client) and a request can be cancelled by ID. |
| I2 | Rolling numbers per route | next | The ring holds raw rows, so every reader aggregates them again, and a busy server overwrites 10,000 rows in under a second. Done when `quackapi_route_stats()` returns rate, error rate and p50, p99 per route over the last minute, kept as counters and not derived from the ring. |
| I3 | Saturation | next | Busy workers, waiting requests, rejected requests and Postgres pool use are the first questions when a server is slow. Only access-log overflow is in `/healthz`. Done when these are columns of `quackapi_servers()`. |
| I4 | Live tail | after I1 | A route that streams finished requests as server-sent events, built on the existing stream support. |
| I5 | `/metrics` in Prometheus text format | after I2 | It is the same counters as I2 and I3 in another format, and it is what an operator will ask for first. |

### 5. Upstream

| ID | Item | Status | Why |
|----|------|--------|-----|
| U1 | DuckDB's `postgres` extension sends Parse, Describe and Execute as three round trips, then `DISCARD ALL` | needs alok | It is what is left of the Postgres gap. The fix belongs in duckdb-postgres, not here. |
| U2 | Report the DuckDB lost-update bug | needs alok | A reproduction exists. It is a report to another project. |

## The data set

`bench/rig/seed.sql` builds `world` (10,000 rows, 2 integer columns) and `orders` (100,000 rows, 6 columns,
evenly distributed, no NULLs). Both fit in cache and neither stresses the response writer.

Each addition is one unit of work: a table in `seed.sql`, a route on both servers, a row in `tests`, and an
`answer` test proving the two servers return the same bytes. Add them one at a time, in this order.

| ID | Addition | What it tests |
|----|----------|---------------|
| T1a | NULLs in every column type | The commonest way two JSON encoders differ |
| T1b | Timestamps with time zone, dates, DECIMAL, UUID, HUGEINT, BLOB | Each has more than one valid JSON form; the two sides must agree |
| T1c | Nested values: STRUCT, LIST, MAP, JSON | quackapi's claim that the query types the response |
| T1d | A wide table, 50 columns | Cost per column, not per row |
| T1e | Text: long strings, escapes, emoji, right-to-left, control characters | JSON escaping, and bytes against characters in lengths |
| T1f | Skewed keys (Zipf), so a few rows get most lookups | Uniform keys flatter every cache |
| T1g | A table larger than memory, 10 million rows or more | Lookups that reach the disk |
| T1h | A second table and a join route (`orders` to `customers`) | The case for running the API in the database |
| T1i | Response sizes from 100 bytes to 10 MB on one route | Where each server's response writer stops scaling |
| T1j | Writes to DuckDB: insert, update, delete, mixed with reads | Today inserts run on Postgres only. FastAPI needs one process for this; say so in the result. |

## HTTP coverage

The rig's 13 speed tests are GET and POST, JSON, keep-alive. Its 10 answer tests check status codes for auth and
validation. `test/conformance/` (93 cases) and `test/ultra/` (50) check quackapi's answers more widely but do not
all compare with a live FastAPI. S2 is complete when the rig has, on both servers:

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
| More FastAPI features (OIDC, cookie sessions) before the listing | They are tracked in `docs/FEATURE_STATUS.md`. The listing is judged on what works and on the evidence, and both have gaps above that matter more. |
| Speed tests on shared CI runners | Timing there is noise. Only answer tests go in CI (T3). |

## Done

| What | PR |
|------|----|
| A repeat request plans its handler once; handlers that read no table skip DuckDB's planner | 74 |
| Responses written straight from column vectors; JSON bodies read without extra queries | 77 |
| The fast path stays on when the Postgres extension is loaded | 81 |
| Self-dispatch nesting is bounded | 76 |
| Invalid OpenAPI defaults, silent port sharing, 500s on write conflicts | 78 |
| HTTP conformance suite, 93 cases against real sockets, in CI | earlier |
