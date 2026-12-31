# Running SQL sent by the caller

Two ways to run SQL that arrives as text: an exec route, which accepts it over HTTP, and
`quackapi_selfdispatch`, which runs it from inside a query without HTTP.

## Exec routes (`AS $sql`)

A handler that is exactly one parameter runs the request's SQL text itself —
an HTTP door to the database, without a loopback through another client:

```sql
CREATE AUTH ops AS API_KEY;
CREATE ROUTE sql POST '/sql' REQUIRE ops
  PARAM sql VARCHAR MIN_LENGTH 1
  AS $sql;
```

```sh
curl -X POST http://127.0.0.1:8000/sql -H 'X-API-Key: …' \
  -H 'Content-Type: application/json' \
  -d '{"sql":"CREATE TABLE t AS SELECT 1 AS id; INSERT INTO t VALUES (2); SELECT * FROM t"}'
# [{"id":1},{"id":2}]
```

| Behavior | Detail |
|----------|--------|
| **Recognised** | The handler, trimmed, is one `$name` and nothing else. `CREATE` skips handler validation for it; `$claims_*` never qualifies |
| **Binding** | The parameter binds like any other (JSON body field, form field, query string, `HEADER`/`COOKIE`), so `PARAM … MIN_LENGTH`/`DEFAULT` apply |
| **Execution** | The text is split into statements with DuckDB's parser and each runs once, in order, on the request's connection — DDL, DML, `PRAGMA`, `SET`, `INSTALL`/`LOAD`, `COPY`, `ATTACH` |
| **Response** | The **last** statement's result, through the usual negotiation (JSON default, `Accept: text/csv`, `application/x-ndjson`, `application/vnd.apache.arrow.stream`, route `FORMAT`; `html`/`text` columns). A last statement with no columns (`SET`, `PRAGMA …`) answers `[]` |
| **Errors** | The first failing statement stops the batch — later statements never run — and answers **422** with a FastAPI-shaped `detail` whose `loc` is the parameter (`["body","sql"]`) and whose `msg` is DuckDB's error (`Statement 2 of 3 failed: …` for a batch). Earlier statements are not rolled back unless the batch opened its own `BEGIN` |
| **Limits** | `REQUIRE` runs before any request SQL; `query_timeout_ms` bounds the whole batch (504); `max_response_bytes` applies to the last result |
| **Session** | Each request gets its own connection: `SET`, `TEMP` objects and open transactions end with the request. `SET GLOBAL`, tables and `ATTACH` persist |
| **Policies** | Request SQL cannot be policy-rewritten, so while any row-access or masking policy is bound an exec route answers 403 |

An exec route executes arbitrary SQL with the server's privileges. Keep it on
loopback or behind `REQUIRE`.

## `quackapi_selfdispatch(sql)`: the exec route without HTTP

This section is the full description. To use it for real work, with values, limits, lists of steps, trial runs and
queues, start with [Self-dispatch: SQL that runs SQL](self-dispatch.md).

Do not write `SELECT unnest(quackapi_selfdispatch(…))`: DuckDB copies the call for every field of the receipt, so **the SQL runs
twelve times**. `FROM quackapi_selfdispatch(…)` has the same columns and runs it once.

`quackapi_selfdispatch(sql)` returns the receipt `quackapi_post` gives for
`POST {"sql": sql}` to an exec route — same `STRUCT(status, reason, body,
headers, error, reused_connection, body_blob, columns, rows, started_at, elapsed_ms, attempts)`, same status codes and bodies — but runs the
SQL on this process's own database, so no HTTP worker is involved:

```sql
-- One receipt per statement, with native values before JSON serialization.
SELECT receipt.rows[1].v AS v
FROM (SELECT quackapi_selfdispatch('SELECT ' || range || '::BIGINT AS v') AS receipt FROM range(3));
-- 0, 1, 2: each v retains its native INT64 type inside VARIANT.
```

A self-post holds a server worker while the SQL it posted posts again, so nested
fan-outs (`array_agg(quackapi_post(...))` inside posted SQL) exhaust a fixed
`worker_threads` pool and wait on each other until their timeouts.
`quackapi_selfdispatch` uses a fresh `Connection` per row and DuckDB 2.0's task scheduler.
Nested scalar calls execute inline rather than waiting for capacity in their
own pool. Table calls submit a resumable query and yield the SQL pipeline.
An exec route with no `STATUS`, `EMPTY STATUS`, `ENVELOPE object` or non-JSON
`FORMAT`/`Accept` runs the same code, so the two answer alike.

| Behavior | Detail |
|----------|--------|
| **Named arguments** | `params := {name: value}` or `row(…)` fills `$name` or `$1`; `timeout_ms := n`; `lane := 'name'`; `rollback := true`. With a list of statements also `keep_going := true`, and lists for `params` and `lane`. See [the guide](self-dispatch.md) |
| **A list** | `quackapi_selfdispatch(['…', '…'])` runs the statements in order on one connection and returns a list of receipts (the table form: a row for each). After a failure the rest get status 424 |
| **Waiting** | Time spent waiting for a lane does not count towards the time limit of the statement |
| **Refused** | `threads`, `worker_threads`, `external_threads` and `async_threads` cannot be changed from inside a dispatch or an exec route: DuckDB would wait for the very thread that asks |
| **Execution** | Every statement completes in order on a fresh connection; the last one answers. Scalar batches admit up to 32 native tasks; execution concurrency follows DuckDB's `threads` setting |
| **Threads** | `quackapi_selfdispatch_max_threads` (default 256) caps admitted scalar tasks across calls. It creates no private worker threads. Nested calls, a single engine thread, or exhausted admission run inline. `0` always runs scalar rows inline |
| **Response** | JSON array, `html`/`text` column modes, `location`/`set_cookie` columns as `headers`; `[]` for a final `SET`/`PRAGMA`. `columns` is `LIST<STRUCT(name VARCHAR, type TYPE)>` with native logical types (`columns[1].type::VARCHAR` displays the type name); `rows` is `LIST<VARIANT>` of native row structs. Empty results retain `columns` and return `rows = []`. No `Accept` negotiation |
| **Errors** | 422 `{"detail":[{"loc":["body","sql"],…}]}` for a failing statement, 504 past the deadline, 507 past `quackapi_max_response_bytes`, 500 for an internal error. `error` holds the message whenever `status` is 400 or more; `NULL` in, `NULL` out |
| **Budget** | Inside a served request (a route, `quackapi_request`), the server's `query_timeout_ms` and `max_response_bytes`, as the exec route uses; elsewhere the session's `quackapi_query_timeout_ms` (default 30 s) and `quackapi_max_response_bytes`. A nested call inherits its caller's budget |
| **Deadline** | One absolute deadline per call, inherited by nested SQL and outbound I/O. Native query execution checks it alongside `max_execution_time`. Caller interruption cancels admitted rows. Blocked native tasks remain owned and are drained before the database closes; inline work returns at its next interrupt point |
| **Headers** | `Content-Type`, `Location`, `Set-Cookie` only — no transport headers (`Content-Length`, `X-Request-ID`); `reused_connection` is `false` |
| **Policies** | While any row access or masking policy is bound, every row answers the exec route's 403 `{"detail":"Policy denies unauthenticated access"}`: neither can rewrite arbitrary SQL to apply a policy, so both fail closed |
| **Not applied** | Route `REQUIRE`, middleware, access log and rate limits: it is a SQL function with the caller's privileges, not a request |
| **Visibility** | The inner connection runs its own transactions: it does not see the caller's uncommitted writes, and what it commits is visible to the caller's next transaction |

The table forms release the pipeline while work is pending:

```sql
FROM quackapi_get('https://example.com/api/42');
FROM quackapi_post('https://example.com/api', '{"n":42}', content_type := 'application/json');
FROM quackapi_selfdispatch('SELECT 42 AS answer');
```

They emit the receipt fields as columns. HTTP calls run on threads
of their own, see [how many at once](call-other-services.md#how-many-calls-at-once); submitted SQL advances through native query tasks and completion. The scalar
forms retain row-wise NULL handling and the existing STRUCT result. Native VARIANT
objects, arrays, scalars, and nulls serialize as JSON values rather than display
strings. `quackapi_post` sends the supplied body text unchanged; it does not
serialize SQL VARIANT values for the caller. Native
triggers execute in the mutation's own transaction through HTTP and local exec.
The caller's native `max_execution_time` deadline also bounds nested execution
and outbound I/O; an expired native limit raises DuckDB's timeout error.
DuckDB 2.0 currently rejects `RETURNING` on a table with `FOR EACH ROW` triggers;
route creation surfaces that native error before serving requests.
