# Quack API: a systems skeptic's review

Written 2026-12-22 against commit `7281e02` (DuckDB 2.0.1, linux_amd64). The brief was to be blunt:
test the claims, measure against a FastAPI + DuckDB equivalent, and say what breaks. Everything
marked **measured** was run on a 4 vCPU / 15 GB Xeon VM, load generator (`oha`) on the same box, so
read ratios, not absolute numbers. Scripts and raw results are in [`systems-skeptic/`](systems-skeptic/).
Anything I could not run is marked **not run**.

## Verdict

Quack API is a good idea executed further than I expected, and it is being sold with the wrong
headline. "The HTTP server and the database are the same process for the first time" is not true and
not the point. What is true: for endpoints that are a query, it deletes the layer that does nothing
but copy rows into Python objects and back out as JSON, and that layer is where FastAPI spends its
time. Under concurrency it is 2 to 3.5 times faster with a quarter of the code, and its default
overload behaviour is better than FastAPI's.

It also has one hole that would take it down in front of real browsers today (idle keep-alive
connections eat the worker pool), routes that vanish on restart, and a same-process design where one
bad extension kills the API, the scheduler, the queue and the only writer to the data at once. None
of that is fatal. All of it has to be said out loud.

## The problems HTTP servers actually have, and what this does about them

Ranked roughly by how often they cost teams time and money.

| # | Problem | Quack API | Evidence |
|---|---------|-----------|----------|
| 1 | The same shape declared four times (table, ORM model, DTO, OpenAPI) and drifting | **Addresses**, with a catch | One definition; OpenAPI is derived from the prepared statement. Catch: drift moves to runtime (see limit 4) |
| 2 | ORM and serialization overhead, N+1 queries | **Addresses** | No ORM, one statement per route. Measured 2 to 3.5x throughput at 32+ clients |
| 3 | App-to-DB connection pools: exhaustion, sizing, leaks | **Addresses**, then reinvents | No pool to an embedded DB. But the fixed 32-thread HTTP pool is the new pool, and it starves (limit 1) |
| 4 | Broken authorization (OWASP API #1, #3, #5) | **Could** | Row and masking policies keyed on verified JWT claims live where the data lives, which is the right place. Today: HS256 only, no auth on WebSocket streams |
| 5 | Unbounded resource use, missing timeouts, overload collapse (OWASP API #4) | **Mostly addresses** | Deadline, response cap and bounded queue are on by default. Measured: FastAPI collapsed where Quack API shed load. Two holes (limits 1 and 6) |
| 6 | SQL injection | **Addresses** for SQL routes, **reopens** for shell and exec routes | Params are bound. `name=ann' OR '1'='1` returned `[]`. Shell routes: limit 5 |
| 7 | Background jobs, cron, queues needing Redis and a worker fleet | **Addresses** at small scale | Queue is a table, cron is an extension, async is a route (duckstack `/async`) |
| 8 | Deploys, rollbacks, config drift | **Half** | `CREATE OR REPLACE ROUTE` is a hot reload with no restart. But routes are not in the catalog and not transactional (limit 2) |
| 9 | Observability | **Partly** | JSON access log, request id, W3C `traceparent`, access log into a table you can query. No metrics endpoint or OTLP export found in `src/` |
| 10 | Dependency sprawl and patching | **Trades** | No Python tree. Instead: community extensions fetched at runtime, a vendored httplib, builds pinned to one DuckDB version, one maintainer |
| 11 | Horizontal scale and high availability | **Does not** | One writer per file. A restart is downtime |
| 12 | TLS | **Does not** | Needs a reverse proxy, by design |
| 13 | Error bodies leaking internals | **Worse** | A broken route answers 500 with the binder error and the SQL text |

## The five claims

**1. "First time the HTTP server and the database are the same process." False.**
ClickHouse has `CREATE HANDLER name URL '/users/(?P<id>\d+)' AS SELECT ... {id:UInt64}`, which is
route DDL with typed parameters in an OLAP database. SQL Server 2005 had `CREATE ENDPOINT ... FOR SOAP`
(deprecated in 2008). Oracle has served HTTP from inside the database since the embedded PL/SQL
gateway. Omnigres `omni_httpd` runs the HTTP server in Postgres workers with handlers in SQL. kdb+,
CouchDB and ArangoDB Foxx all answer HTTP from the database process. And FastAPI + DuckDB is
*already* one process, because DuckDB is a library. What Quack API removes is not a process
boundary. It removes the interpreter between the socket and the query.

What is actually new: an **embedded** analytical engine, so the whole backend is one file you can
start in a test, plus framework-level features the others lack in one place (422 bodies shaped like
FastAPI's, OpenAPI, auth, groups, queue, streams, policies as DDL). That is a real combination.
Say that instead.

**2. "Types and validation come from the database, so no Pydantic." Mostly true for requests, not for responses.**
Measured: bad path int, out-of-range, missing field, wrong body type, malformed JSON and overflowing
BIGINT all return 422 with the same `loc`/`type` structure Pydantic gives. Wrong method gives 405.
What you do not get:
- **A response contract.** A `SELECT *` route started returning a new `ssn` column the moment the
  table gained one. Pydantic's `response_model` would have dropped it.
- **Safe numbers.** BIGINT, HUGEINT and DECIMAL go out as bare JSON numbers. `JSON.parse` turned
  `9223372036854775807` into `9223372036854776000` and a DECIMAL(38,10) into a float. FastAPI sends
  Decimal as a string. For money or 64-bit ids this silently corrupts data in every JavaScript client.
- **Nested bodies without a second extension.** `BODY SCHEMA` needs `json_schema` from a different
  repository (**not run**: that host is blocked here).

**3. "Routes are defined once, in SQL." True, and they are forgotten on restart.**
Measured: create a route, close the database, reopen: zero routes, table still there.
`BEGIN; CREATE ROUTE; ROLLBACK` leaves the route in place. So "defined once" means "re-run your
setup file on every boot", and a route cannot be deployed atomically with the schema change it needs.

**4. "A route can be shellfs, so you have all of computing." True, and it costs what a fork costs.**
**Not run** with shellfs itself (extension host blocked), so this is from the code and from
measuring the unavoidable part: spawning `python3 -c 'print(1)'` costs 14 ms here, and 61 ms once it
imports `json` and `urllib`. An in-process route costs 0.6 ms. A Python shell route therefore tops
out around 70 requests a second per core, and each one holds one of 32 workers while it runs. That
is CGI. Fine for a deploy hook, wrong for a hot path. The isolation is the upside: a crashing child
cannot take the server with it.

**5. "About 30% less code." Understated for query-shaped endpoints, and the code did not disappear.**
Five matched routes with validation: 16 lines of SQL against 62 non-blank lines of idiomatic FastAPI
with response models (916 against 2,106 characters). That is 74% fewer lines. The honest accounting
adds the 24,500 lines of C++ in this extension that you now depend on instead of FastAPI, Starlette
and Pydantic, which have thousands of production users finding their bugs.

## Measurements

Same DuckDB file (1M-row `items`), same five routes, one process each. FastAPI uses sync handlers,
a cursor per request, Pydantic response models, uvicorn with uvloop. Six seconds per cell.

| Route | Clients | Quack API req/s | FastAPI req/s | Ratio | Quack API p50 / p99 ms | FastAPI p50 / p99 ms |
|---|---:|---:|---:|---:|---|---|
| hello (no table) | 1 | 1,526 | 3,786 | 0.4x | 0.62 / 1.0 | 0.23 / 0.55 |
| hello | 128 | 7,800 | 3,432 | 2.3x | 3.2 / 27 | 36 / 55 |
| point lookup | 1 | 518 | 429 | 1.2x | 1.9 / 3.4 | 2.3 / 3.6 |
| point lookup | 32 | 2,364 | 719 | 3.3x | 11 / 53 | 44 / 66 |
| point lookup | 128 | 2,191 | 631 | 3.5x | 12 / 73 | 205 / 488 |
| 1,000 rows | 32 | 400 | 119 | 3.4x | 77 / 173 | 272 / 423 |
| aggregate over 1M rows | 32 | 241 | 237 | 1.0x | 132 / 231 | 134 / 233 |
| insert | 32 | 1,215 | 714 | 1.7x | 26 / 77 | 44 / 66 |
| insert | 128 | 1,255 | 625 | 2.0x | 26 / 82 | 207 / 504 |

Reading it:
- **Single client, it is no faster, and on a trivial route it is slower.** Every route pays for a
  fresh connection and a prepare, about 0.6 ms. FastAPI answers a constant in 0.23 ms.
- **The win is concurrency**, because there is no GIL between the socket and the engine. FastAPI's
  p50 at 128 clients is 8 to 17 times worse.
- **When the query dominates, the framework does not matter.** The aggregate is a tie.
- Memory is a wash: 115 MB idle each, Quack API 180 MB against FastAPI 240 MB under load (the
  Quack API number includes a Python host process I used to load the extension).
- A 1.9 ms primary-key lookup is slow for either stack. This engine is not built for point reads.

Overload, **measured** with 400 simultaneous 2-second queries and a 3 s budget: Quack API answered
288 with 504, dropped 112 connections, and was healthy again in 27 s. FastAPI queued everything,
timed out 270 clients at 120 s and could not answer `/hello` for a minute. Quack API's defaults are
the better ones.

## Real limits, worst first

1. **Idle connections starve the server. Measured.** 32 clients that made one request and then sat
   idle on keep-alive (what browsers do) made the next client wait 9.97 s. 32 sockets that connect
   and send nothing: 9.5 s. 40 half-sent requests: 39.5 s. uvicorn answered in 1 to 3 ms in every
   case. A worker thread is parked on each connection. Thirty-two open tabs, or one `for` loop of
   `nc`, is a full outage including `/health`. Put a proxy in front or fix the model; today this is
   the thing that would page you.
2. **Routes are process state. Measured.** Not in the catalog, not transactional, gone on restart.
3. **Same process, same fate.** Not a benchmark, just the design: a segfault in any loaded
   extension, or the kernel OOM killer, takes the API, cron, the queue workers and the only writer
   together. DuckDB's own out-of-memory is contained (measured: error returned, server alive), but
   resident memory was 2.2 GB under a 2 GB limit after the queries had ended.
4. **Schema drift fails at request time. Measured.** Rename a column and the route answers 500 with
   `Binder Error ... LINE 1: SELECT id, name FROM people` in the body. Nothing re-checks routes
   when the schema changes.
5. **Shell routes throw away the injection safety.** duckstack's `/ci/wait` renders `$repo` and
   `$run` into a shell command with `autoescape := false`. Read, **not run**: a `repo` containing
   `; rm -rf ~ #` is a command. That server is loopback-only, which is the only reason it is fine.
   The same applies to exec routes (`AS $sql`): measured, it read `/etc/passwd` when asked.
6. **The query deadline has a hole. Measured.** `SELECT len(range(100000000))` ran 15 s under a 3 s
   budget, because the work happens during planning. That server also took over 10 s to start, which I
   put down to the same folding at `CREATE ROUTE` time.
7. **Concurrent updates to one row fail. Measured.** 32 clients incrementing one counter: 81% got
   500 `Conflict on tuple deletion`. FastAPI + DuckDB fails the same way, so this is the engine, but
   it means no hot rows, and the status should be 409 with a retry, not 500.
8. **Overload is a closed socket, not a 503. Measured.** 112 clients saw a reset with no response.
9. **Startup reaches for the network.** `quackapi_serve` took 6 to 8 s to return here while trying
   to fetch `curl_httpfs`, even with `http_client := 'httplib'`. Partly this sandbox, but a server
   that downloads code at start is a supply-chain and air-gap problem regardless.
10. **Exec batches are not atomic. Measured.** Statement 3 failed, statements 1 and 2 stayed.
11. Already admitted in the README and still true: no TLS, HS256 only, one writer, responses
    buffered whole in memory (16 MiB cap), no auth on WebSocket streams.

## Where it is honestly better

- Concurrent read APIs over data that is already in DuckDB or reachable from it. 2 to 3.5x, measured.
- Defaults under overload. Deadlines and bounded queues exist before you ask for them.
- One artifact. A backend is a `.sql` file and a binary. `quackapi_request` runs a route with no
  socket, so route tests are plain SQL.
- Hot reload. `CREATE OR REPLACE ROUTE` on a live server. Broken SQL is rejected at create (measured).
- Formats for free. Per the README the same route answers JSON, CSV, NDJSON or Arrow by `Accept`
  header (**not run**). Doing that in FastAPI is real work.
- The access log can be a table. Your API's traffic is queryable by the API.

## Prior art, and how this differs

| System | Same idea | Difference |
|---|---|---|
| ClickHouse `CREATE HANDLER` | Route DDL, typed params, OLAP | A server, not embedded. No FastAPI-shaped validation errors, OpenAPI or queue |
| Omnigres `omni_httpd` | HTTP server inside Postgres, handlers in SQL | Closest in spirit. OLTP engine, handlers are functions, routing is a table |
| PostgREST, Hasura | API derived from schema | Separate process. You get the API the schema implies, not routes you write |
| Datasette | SQL to JSON and HTML over an embedded DB | Python process around SQLite, read-mostly |
| SQL Server native XML web services | `CREATE ENDPOINT` DDL in 2005 | Deprecated in 2008 and later removed. My reading of why: security surface, and ops teams refusing to expose the database |
| Oracle embedded PL/SQL gateway, APEX | HTTP into stored procedures | Heavy, proprietary, stateful sessions |
| Query.Farm `httpserver` (DuckDB) | HTTP listener in DuckDB | One SQL endpoint. No routes, params or validation |

The SQL Server history is the warning: the idea was shipped by Microsoft and withdrawn, not because
it was slow but, as I read it, because people would not put the database on the network. Quack API's answer has to
be the two-process layout alok already uses: a thin Quack API front that owns HTTP, and the data
process behind it on the Quack protocol.

## What routes make possible that is worth building

1. **Schema-change guard.** A function that re-prepares every route and fails CI. Fixes limit 4 and
   turns "types from the database" into a contract.
2. **Routes in the catalog.** Persist and make them transactional so a migration and its route ship
   or roll back together. Nobody else in the prior art has that.
3. **Response contracts.** `RETURNS (id BIGINT, name VARCHAR)` on a route, checked at create.
   BIGINT and DECIMAL as strings by default.
4. **Read replicas by route.** `GROUP ... ON replica` fanning reads to read-only processes on the
   same file via `SO_REUSEPORT`. The bench notes already show eight processes on one port.
5. **Time-travel and cached routes.** `CACHE 60s` materialized by the engine; `AS OF` a snapshot.
6. **Policy-first multi-tenancy.** Row policies on JWT claims are the feature that answers OWASP's
   number one API risk at the layer that cannot be bypassed. Add RS256 and it is a selling point.
7. **Sandboxed shell routes.** A `COMMAND` route type that takes an argv list, never a string, with
   a concurrency cap of its own. Keeps "all of computing" and removes limit 5.
8. **Traffic as data.** Access log table plus the routes table gives per-route latency, error
   budgets and unused-route detection as SQL views shipped with the extension.

## Fix order

Idle-connection starvation first (it is an outage). Then persistent routes, the schema-change
guard, numbers as strings, 409 on conflicts, 503 on overload, and scrubbed 500 bodies. After that
the headline can be "a typed API in sixteen lines that outruns FastAPI under load", and it will
survive someone like me checking.

## Sources

- [ClickHouse CREATE HANDLER](https://clickhouse.com/docs/reference/statements/create/handler)
- [Omnigres omni_httpd](https://docs.omnigres.org/omni_httpd/intro)
- [Native XML Web Services: deprecated in SQL Server 2008](https://technet.microsoft.com/en-us/library/cc280436.aspx)
- [OWASP API Security Project](https://owasp.org/projects/api-security-project)
