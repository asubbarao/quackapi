# Quack API: a systems skeptic's review

Revised 2026-12-23, against commit `7281e02` (DuckDB 2.0.1, linux_amd64). The brief was to be blunt:
test the claims, measure against a FastAPI + DuckDB equivalent, and say what breaks. **Measured**
means run on a 4 vCPU VM with the load generator on the same box, so read ratios, not absolute
numbers. **CI** means run on a GitHub Actions runner with the published `quackapi` and `shellfs`
builds (workflow "Research skeptic"). Scripts and raw results are in [`systems-skeptic/`](systems-skeptic/).

## What the first version got wrong

1. **It never tested self-dispatch**, which is the part that has no equal. It is now the first section.
2. **It called idle keep-alive connections a defect.** It is a default. `worker_threads`,
   `keep_alive_timeout_sec`, `keep_alive_max_count` and `read_timeout_sec` exist on `quackapi_serve`,
   and with them set the problem is gone (table below).
3. **It dismissed the novelty by listing ClickHouse, SQL Server 2005 and Omnigres.** Those systems
   declare HTTP routes in SQL. None of them does what a Quack API route can do inside one statement.
   The comparison is redone capability by capability.

## Verdict

The claim that holds, stated precisely: **Quack API is the only shipped system I could find where an
embedded database is the HTTP server and a route is one declarative statement that can write and run
further statements per row (queries, DDL, file reads and writes, outbound HTTP, shell and Python), in
parallel across DuckDB's threads, with every result and every error returned to that same statement
as typed rows.** Pieces of that exist elsewhere. The combination does not.

On top of that, for plain query-shaped endpoints it is 2 to 3.5 times faster than FastAPI + DuckDB
under concurrency in a quarter of the code, and it sheds overload where FastAPI freezes.

What still has to be said out loud: routes are lost on restart, a schema change breaks a route only
at request time, shell routes are injectable unless the author quotes, and one process means one
fate. Those are in the limits section with evidence.

## Self-dispatch: what one statement can do

`quackapi_selfdispatch(sql)` runs SQL text on the same database from inside a query and returns a
receipt (`status`, typed `rows`, `columns`, `error`). Because the text is built from rows, a CTE can
generate a different statement per row and the next CTE can read what came back.

| Pattern | Result | Where |
|---|---|---|
| Ordered steps in one statement: `CREATE TABLE`, `ALTER`, `INSERT`, `CREATE TABLE AS`, `DROP`, `SELECT` | Works. Steps aggregated with `string_agg(sql, '; ' ORDER BY idx)` into one dispatch ran in order and returned the last result | Measured |
| Dependent stages: stage 2's SQL is built from stage 1's receipt, stage 3 drops the table | Works, 18 ms for three stages | Measured |
| Write a file, `chmod` it, run Python on it, read Python's answer back as rows | Works in one statement: mode came back `640`, Python's sum `400`, 29 ms | CI |
| 10 outbound API calls of 100 ms each from one statement | 108 ms (serial: 1,000 ms) | Measured |
| 100 such calls | 616 ms (serial: 10,000 ms), 16x | Measured |
| 32 shell commands that each take 0.5 s (real shellfs) | 8.1 s at `threads = 4`, **1.02 s at `threads = 32`** (serial: 16 s), 16x | CI |
| Write 400 files of five formats, one dispatch per file | 400 of 400 ok in 106 ms (CI), 212 ms (local) | Both |
| Walk 400 files, pick the reader with `CASE` on the extension (`read_csv`, `read_csv` with tab, `read_json`, `read_text`, `read_blob`), dispatch one read per path | 400 of 400 ok in 124 ms (CI), 287 ms local. The same reads as a Python loop: 453 ms | Both |
| 16 CPU-heavy aggregations dispatched together | 1.29 s against 2.80 s one after another | Measured |
| A failing step in the middle of a batch | Receipt is 422 and names the statement (`Statement 2 of 3 failed: ...`). It is data, not an exception, so the outer query continues | Measured |

Three things to know, all measured:

- **Order is a setting.** With `SET quackapi_selfdispatch_max_threads = 0`, one dispatch per row runs
  in row order: `array_agg(selfdispatch(s) ORDER BY idx)` and `unnest ... WITH ORDINALITY` both kept
  200 logging steps in order in 10 of 10 trials, and `CREATE`, `ALTER`, `INSERT`, `SELECT`, `DROP` as
  five separate rows all answered 200. At the default (256) the same statements run in parallel: 18
  to 71 of the 200 steps ran out of order per trial and the dependent DDL rows failed with 422. So
  pick per statement: 0 for procedural steps, the default for fan-out. Aggregating the steps into
  one dispatch, or chaining CTEs on the previous receipt, is ordered at any setting.
- **Parallelism is DuckDB's `threads`.** I/O-bound dispatch scales with it directly (4 threads: 2x,
  32 threads: 16x on the same 4-core runner). For shell and HTTP fan-out, raise `threads` above the
  core count.
- **A batch is not a transaction** unless it opens one. After a failed step the earlier steps stay.

hostfs has no published linux_amd64 build for DuckDB 2.0.1 (404 from the community repository), so
the walk used `glob()`. The per-file `CASE` reader is the same either way.

### As a route

One route that calls 10 APIs concurrently, writes the answers to a JSON file, reads the file back
and returns a summary: 15 lines of SQL, 29 lines of async FastAPI with httpx. **Measured**: both
answer in 114 ms p50 with one client. At 8 clients on 4 threads FastAPI's event loop is ahead
(33 against 26 requests a second), because dispatch concurrency is bounded by `threads`.

Shell routes with real shellfs, **CI**, per request including the curl client: plain SQL route
3 to 4 ms, `echo` through shellfs 6 to 8 ms, `python3 -c` through shellfs 24 to 29 ms. So a shell
route costs about 3 ms and a Python route about 20 to 25 ms. That is fine for most internal services
and wrong for a hot path.

## Who else can do this

Checked against the capability list, not against "serves HTTP".

| Capability | Quack API | ClickHouse | SQL Server 2005 | Omnigres / Postgres |
|---|---|---|---|---|
| HTTP routes declared in SQL | Yes | Yes, [`CREATE HANDLER`](https://clickhouse.com/docs/reference/statements/create/handler) | Yes, [`CREATE ENDPOINT`](https://technet.microsoft.com/en-us/library/cc280436.aspx), SOAP only, since removed | Yes, [router table and SQL functions](https://docs.omnigres.org/omni_httpd/intro) |
| Embedded: one process started from a file, no server install | Yes | No | No | No |
| A query generates statements per row and runs them, results back as typed rows | Yes | No | No. Dynamic SQL is procedural T-SQL, not usable inside a `SELECT` | Partly: [`dblink`](https://www.postgresql.org/docs/14/contrib-dblink-exec.html) or a custom PL function, and the caller must declare the result columns |
| Those statements run in parallel | Yes, follows `threads` | No | No | No, serial |
| DDL steps in sequence from one statement | Yes | No | No (a batch, not a statement) | Through `dblink_exec`, one connection each |
| Several outbound HTTP calls from one query | Yes, 10 in 108 ms | Reads only, through table functions | Not built in | Yes, [`omni_httpc.http_execute`](https://docs.omnigres.org/omni_httpc/reference) takes several requests |
| Run a shell or Python command given as text in the query | Yes, shellfs | No. [`executable()`](https://clickhouse.com/docs/reference/functions/table-functions/executable) runs a named script from the server's `user_scripts` folder | [`xp_cmdshell`](https://learn.microsoft.com/en-us/sql/relational-databases/system-stored-procedures/xp-cmdshell-transact-sql), off by default, a procedure, so not inside a query | `COPY FROM PROGRAM` as superuser, a statement and not an expression; or plpython |
| Errors come back as rows | Yes, receipts | No | No | No |

The ClickHouse, Omnigres and SQL Server cells on routes, `executable()`, `omni_httpc` and
`xp_cmdshell` are from the linked documentation. The cells on dynamic SQL, `COPY FROM PROGRAM` and
ClickHouse's outbound reads are from my own knowledge of those products and were not re-run. A
separate test in this project (quackapi PR 73) ran the same composed program on Postgres 16 and
ClickHouse: Postgres matched only with three custom plpython3u functions and ran serially;
ClickHouse refused arbitrary commands and DDL inside a `SELECT`.

So the accurate statement is not "first database to serve HTTP". It is the claim in the verdict.
The closest relative is Postgres with dblink and PL/Python, which needs procedural code, a declared
result shape and a server, and is serial.

## The problems HTTP servers actually have

| # | Problem | Quack API | Evidence |
|---|---------|-----------|----------|
| 1 | The same shape declared four times (table, ORM model, DTO, OpenAPI) and drifting | **Addresses**, with a catch | One definition; OpenAPI comes from the prepared statement. The drift moves to runtime (limit 2) |
| 2 | ORM and serialization overhead, N+1 queries | **Addresses** | No ORM, one statement per route. 2 to 3.5x at 32+ clients |
| 3 | Glue services: a route that calls three APIs, touches a file and runs a script | **Addresses** | Self-dispatch section. One statement, parallel, errors as rows |
| 4 | App-to-DB connection pools | **Addresses** | No pool to an embedded DB. The HTTP worker pool has sane settings but small defaults |
| 5 | Broken authorization (OWASP API #1, #3, #5) | **Could** | Row and masking policies on verified JWT claims sit where the data is. Today HS256 only, no auth on WebSocket streams |
| 6 | Unbounded resource use, overload collapse (OWASP API #4) | **Mostly addresses** | Deadline, response cap and bounded queue on by default. FastAPI froze where Quack API shed load |
| 7 | SQL injection | **Addresses** for SQL routes | Params are bound: `name=ann' OR '1'='1` returned `[]`. Shell routes need quoting (limit 3) |
| 8 | Background jobs, cron, queues needing Redis and workers | **Addresses** at small scale | Queue is a table, cron is an extension, async is a route |
| 9 | Deploys and rollbacks | **Half** | `CREATE OR REPLACE ROUTE` is a hot reload. Routes are not in the catalog (limit 1) |
| 10 | Observability | **Partly** | JSON access log, request id, W3C traceparent, access log into a table. No metrics endpoint or OTLP export found in `src/` |
| 11 | Dependency sprawl | **Trades** | No Python tree. Instead: extensions fetched at runtime, builds pinned to one DuckDB version, one maintainer |
| 12 | Horizontal scale, high availability | **Does not**, alone | One writer per file. The two-process layout (Quack API front, compute behind on the Quack protocol) is the answer and was not benchmarked here |
| 13 | TLS | **Does not** | Reverse proxy, by design |

## Plain routes against FastAPI + DuckDB

Same DuckDB file (1M-row `items`), same five routes, one process each. FastAPI: sync handlers, a
cursor per request, Pydantic response models, uvicorn with uvloop. **Measured**, six seconds a cell.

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

- With one client it is no faster, and a trivial route is slower: about 0.6 ms for a fresh
  connection and a prepare.
- The win is concurrency. There is no GIL between the socket and the engine.
- When the query dominates (the aggregate) it is a tie.
- Code: 16 lines of SQL against 62 non-blank lines of FastAPI with response models.
- Validation: bad path int, out of range, missing field, wrong type, malformed JSON and BIGINT
  overflow all returned 422 with the same `loc`/`type` shape Pydantic gives.
- Overload, 400 simultaneous 2-second queries with a 3 s budget: Quack API answered 288 with 504,
  dropped 112 connections and was healthy in 27 s. FastAPI timed out 270 clients at 120 s and could
  not answer `/hello` for a minute.

## Keep-alive and idle connections

Each connection holds a worker thread while it is open, so the limit on open connections is
`worker_threads`. The defaults are 32 workers, a 10 s keep-alive and a 30 s read timeout. **Measured**,
time for a new client to get `/hello` answered:

| `quackapi_serve` settings | 32 idle keep-alive clients | 1,000 idle keep-alive | 300 silent sockets | 300 half-sent requests | hello req/s at 32 clients |
|---|---|---|---|---|---|
| defaults | 9,965 ms | 1.4 ms | connection dropped | connection dropped | 6,984 |
| `worker_threads := 256` | 1.5 ms | 1.6 ms | 9,699 ms | 39,707 ms | 7,854 |
| `keep_alive_timeout_sec := 1` | 963 ms | 3.1 ms | connection dropped | connection dropped | 6,538 |
| `keep_alive_max_count := 1` (no keep-alive) | 2.2 ms | 1.7 ms | connection dropped | connection dropped | 5,581 |
| `worker_threads := 1024, keep_alive_timeout_sec := 2, read_timeout_sec := 5` | **1.9 ms** | **1.5 ms** | **2.3 ms** | **2.2 ms** | 6,410 |

With the last row everything answers in about 2 ms, memory is 99 MB against 89 MB, and throughput
is unchanged. So this is not a defect. Two things remain worth doing in the project: ship larger
defaults (32 workers is small for anything a browser talks to), and say in the README that open
connections are bounded by `worker_threads`.

## Real limits, worst first

1. **Routes are process state. Measured.** Create a route, close the database, reopen: zero routes,
   table still there. `BEGIN; CREATE ROUTE; ROLLBACK` leaves the route. Every boot re-runs the setup
   file, and a route cannot ship atomically with the schema change it needs.
2. **Schema drift fails at request time. Measured.** Rename a column and the route answers 500 with
   the binder error and its SQL in the body. A `SELECT *` route started returning a new `ssn` column
   the moment the table gained one. Nothing re-checks routes when the schema changes.
3. **A shell route is as injectable as its author makes it. CI.** A route built as
   `'echo hello ' || $name || ' |'` called with `name=x; id` ran `id` and returned the runner's uid.
   SQL parameters are bound, shell text is not. duckstack's `/ci/wait` has the same shape and is safe
   only because it listens on loopback. A shell-quoting function in the extension would close this.
4. **Same process, same fate.** A segfault in any loaded extension, or the kernel OOM killer, takes
   the API, cron, the queue and the only writer together. DuckDB's own out-of-memory is contained
   (measured: error returned, server alive). Shell routes are isolated, which is a real advantage of
   doing risky work through shellfs.
5. **Numbers lose precision in JavaScript. Measured.** BIGINT, HUGEINT and DECIMAL go out as bare
   JSON numbers. `JSON.parse` turned `9223372036854775807` into `9223372036854776000`.
6. **The query deadline has a hole. Measured.** `SELECT len(range(100000000))` ran 15 s under a 3 s
   budget, because the work happens during planning.
7. **Concurrent updates to one row fail with 500. Measured.** 32 clients incrementing one counter:
   81% got `Conflict on tuple deletion`. FastAPI + DuckDB fails the same way, so it is the engine.
   The status should be 409.
8. **Overload is a closed socket, not a 503. Measured.**
9. **Startup reaches for the network.** `quackapi_serve` took 6 to 8 s offline while trying to fetch
   `curl_httpfs`, even with `http_client := 'httplib'`. On CI, with the network, it took 1 s.
10. Already in the README: no TLS, HS256 only, one writer, responses buffered whole (16 MiB cap).

## What to build next

1. **Schema-change guard.** Re-prepare every route and fail CI. Fixes limit 2.
2. **Routes in the catalog**, persisted and transactional. Nothing in the prior art has that.
3. **`shell_quote()` and an argv form for shellfs routes.** Keeps all of computing, removes limit 3.
4. **Dispatch concurrency of its own.** Today I/O fan-out is tied to `threads`, so raising it for
   shell and HTTP work also changes CPU query parallelism. A separate cap would give the 16x by default.
5. **Response contracts.** `RETURNS (...)` on a route, BIGINT and DECIMAL as strings by default.
6. **Larger connection defaults**, 409 on conflicts, 503 on overload, scrubbed 500 bodies.
7. **Policy-first multi-tenancy.** Row policies on JWT claims answer OWASP's first API risk at the
   layer that cannot be bypassed. Add RS256.
8. **Traffic as data.** Access log table joined to `quackapi_routes()` as shipped views.

## Sources

- [ClickHouse CREATE HANDLER](https://clickhouse.com/docs/reference/statements/create/handler)
- [ClickHouse executable table function](https://clickhouse.com/docs/reference/functions/table-functions/executable)
- [Omnigres omni_httpd](https://docs.omnigres.org/omni_httpd/intro) and [omni_httpc](https://docs.omnigres.org/omni_httpc/reference)
- [SQL Server Native XML Web Services, deprecated in 2008](https://technet.microsoft.com/en-us/library/cc280436.aspx)
- [SQL Server xp_cmdshell](https://learn.microsoft.com/en-us/sql/relational-databases/system-stored-procedures/xp-cmdshell-transact-sql)
- [PostgreSQL dblink_exec](https://www.postgresql.org/docs/14/contrib-dblink-exec.html)
- [OWASP API Security Project](https://owasp.org/projects/api-security-project)
