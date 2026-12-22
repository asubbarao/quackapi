# Quack API for someone who builds APIs for a living

*Research note, 2026-12-22. Written from the seat of a backend developer who has shipped many FastAPI + Pydantic and Fastify services and wants to know what changes day to day. It is about Quack API in general, not about any one application.*

## The short answer

I wrote one small service twice: once on FastAPI + Pydantic, once on Quack API. It has five CRUD routes, validation, API-key auth, a request id and audit log, an async export job, a cron job, and a route that shells out to Python. One black-box check of 33 requests ran against both.

- **The code claim holds, and is bigger than 30%.** The Quack API version is 93 lines of SQL. The FastAPI version is 212 lines of Python, written as lean as I could (raw SQL, no ORM). That is 56% fewer lines. The saving is the parts that exist only because the server and the database are different programs: the models, the row mapping, the connection handling and the worker loop.
- **The typing claim mostly holds.** `$priority` took its type from the enum column it was inserted into. A bad value came back as a FastAPI-shaped 422 with no model written anywhere. 31 of 33 answers matched FastAPI.
- **You do lose things, and three of them matter.** Two requests that update the same row at the same time: one of them gets a 500. A database constraint failure is a 500 that prints the constraint. A handler is one statement, so a multi-step transaction means building SQL as text. Details and evidence are in [What you lose](#what-you-lose).

It is not the first time a database has been the HTTP server. PostgREST, Oracle ORDS, CouchDB, ClickHouse's predefined HTTP handlers and Datasette all did versions of it, and the README says so. What is new here is the combination: routes are DDL, validation comes from the statement's own types with FastAPI's error shape, and the route body can be anything DuckDB can reach, including a shell.

## The problems HTTP servers actually have, and what this does to each

This is the list I would give if asked what costs the most in API services, in enterprise and in open source. Sources: the [OWASP API Security Top 10 (2023)](https://owasp.org/projects/api-security-project), Dan Luu's [reading of public postmortems](https://danluu.com/postmortem-lessons/) (configuration changes and badly handled errors are the two largest causes of serious outages; Yuan et al. found 92% of critical failures came from mishandled errors), and Postman's [2025 State of the API](https://nordicapis.com/a-deep-dive-into-the-state-of-the-api-2025/) (93% of teams report collaboration trouble, and inconsistent documentation is the most cited cause).

"Tested" means I ran it. "Read" means I took it from the docs or tests in this repository and did not run it.

### Solved or mostly solved

| Problem | What Quack API does | Evidence |
|---|---|---|
| The same shape is declared three or four times (table, ORM model, request model, response model) and the copies drift | Types are declared once, in the table. Request types come from the prepared statement, response types from the query | Tested. The FastAPI port needs 35 lines of models and two mapping functions. The SQL port has none |
| API docs fall behind the code | `/openapi.json` is generated from the live routes, so it cannot be stale | Tested, with one bug: see [What you lose](#what-you-lose) |
| Connection pools: exhaustion, leaks, tuning, a pooler in front of Postgres | There is no pool and no network hop. The handler runs inside the database | Tested. My FastAPI port failed its first run with a SQLite thread error from the connection dependency. That class of bug has nowhere to live here |
| N+1 queries and ORM overhead | A handler is one statement, so the join happens in the engine | By construction |
| SQL injection | Request values are bound as prepared-statement parameters, never spliced into SQL | Tested, with a caveat below about SQL built as text |
| Mass assignment (a client sets a field it should not) | A handler names the columns it writes. Unknown body fields are ignored | Tested: an extra `colour` field was dropped |
| Runaway requests (OWASP API4) | `RATE LIMIT` on a route, a query deadline, request and response size caps, an admission queue | Tested: a 20-billion-row scan answered 504 at the 3-second deadline, and point lookups running beside two of those scans stayed at 2.2 ms median |
| A broken query ships and fails on the first request | `CREATE ROUTE` prepares the handler. A missing table or column fails at create time | Tested. In the FastAPI port a typo in a SQL string is found only when that route is called |
| Unknown or forgotten endpoints (OWASP API9) | `quackapi_routes()` lists every live route as rows | Tested |
| Background jobs need Redis and Celery | `CREATE QUEUE` gives leases, retries and a dead state in a table. `cronjob` drains it | Tested: a job queued before a restart was still there and done after it |
| Tests need a running server and a test database | `quackapi_request('POST', '/tickets', body, headers := …)` runs the whole request in-process, auth included | Tested: 401 without the key, 200 with it, no socket |
| Access logging and request ids | Every request logs JSON with a request id, trace id, route and latency, to stderr or to a table | Tested |

### Could be solved here, and is not yet

| Problem | Why this design could solve it | What is missing today |
|---|---|---|
| Broken object-level authorization (OWASP API1, the top API risk) | A row access policy sits on the table, so every route, present and future, is filtered by the caller's claims. In a normal service each handler must remember the check | Read, not tested. JWT is HS256 only, with no OIDC or RS256, so it does not plug into a company identity provider yet |
| Leaking fields a caller should not see (OWASP API3) | Masking policies on columns | Read. Against that, `SELECT *` and `RETURNING *` return every column by default, and nothing like a response model pins the output |
| Breaking clients by accident | The spec is derived, so CI could diff `/openapi.json` against the last release and fail on a removed field | Nobody has built the check. Until then a renamed column silently changes the API |
| Error handling (the largest cause of critical failures) | There is no exception path to forget. Bad input is 422, no row is 404, deadline is 504, with no code | The mapping is coarse. Anything else is a 500, and there is no way to say "unique violation means 409" |
| Outages from deploys and config changes | A route can be replaced while serving, atomically, after validation, with no restart | No rolling restart, no second instance to fail over to, and three startup hazards listed below |

### Not solved, or made worse

| Problem | What happens |
|---|---|
| Concurrent writes to one row | Tested. 8 clients, 400 updates to one row: 150 succeeded, 250 got `500 {"detail":"TransactionContext Error: Conflict on update!"}`. The same test on different rows was 400 of 400. FastAPI on SQLite or Postgres queues these writers instead |
| Multi-statement business logic | A handler is one statement. A transfer between two accounts has to go through `quackapi_selfdispatch('BEGIN; …; COMMIT')` with the SQL built as text. Tested: it rolls back correctly, but the route answers 200 with the inner 422 inside the body unless you unpack it yourself |
| Horizontal scale and high availability | One process owns the database file. You cannot run three copies behind a load balancer the way you can with a stateless FastAPI service. A restart is downtime |
| Authentication beyond keys | API key and HS256 JWT. No OAuth flows, no OIDC, no mTLS, no TLS in the process |
| Security misconfiguration (OWASP API8) | The default error bodies print database errors, and in one case the handler's SQL. Tested, shown below |
| Server-side request forgery and file disclosure (OWASP API7) | DuckDB reads files and URLs natively. `CREATE ROUTE f GET '/f' AS SELECT content FROM read_text($p)` served me `/etc/hostname`. One careless route is both bugs at once, and with shellfs loaded it is remote code execution |
| Hiring and tooling | No debugger, no stack trace, no type checker in the editor, no ecosystem of middleware. The team has to be good at SQL |

## The port, side by side

Both versions are in [`port/`](port/): [`app.sql`](port/app.sql), [`app.py`](port/app.py), the shared check [`check.py`](port/check.py), and the Python script both shell out to. The workflow `Research port` runs the pair on GitHub with real extension builds ([run](https://github.com/asubbarao/quackapi/actions/runs/51192539337)).

Create a ticket, on Quack API:

```sql
CREATE ROUTE ticket_create POST '/tickets' REQUIRE staff STATUS 201 ENVELOPE object
    PARAM title VARCHAR MIN_LENGTH 3 MAX_LENGTH 120
    PARAM priority DEFAULT 'normal'
    PARAM tags DEFAULT '[]'
    PARAM estimate_hours DOUBLE DEFAULT NULL GT 0 LE 1000
AS
INSERT INTO tickets (title, priority, tags, estimate_hours, created_by)
VALUES ($title, $priority, $tags, $estimate_hours, $claims_sub)
RETURNING *;
```

The same route on FastAPI needs the `Priority` enum, `TicketCreate`, `Ticket`, the `get_db` and `current_user` dependencies and `to_ticket` before the eight-line handler can be written.

Where the lines go (code lines, comments and blanks left out):

| Part | FastAPI + Pydantic | Quack API |
|---|---|---|
| Imports, config, extension setup | 21 | 8 |
| Table schema | 23 | 17 |
| Request and response models | 35 | 0 |
| Connection, row mapping, auth plumbing | 21 | 2 |
| Request id and audit log | 11 | 6 |
| The nine route handlers | 62 | 45 |
| Queue worker, cron, startup | 39 | 15 |
| **Total** | **212** | **93** |

The FastAPI column is a steelman. A conventional service would add SQLAlchemy models, Alembic migrations and Celery, and the gap would widen. Dependencies: FastAPI and uvicorn installed 15 Python packages. Quack API is the DuckDB binary plus three extensions from two repositories.

The shell route is the part that surprised me. It is eight lines, the Python script's stdout comes back as typed columns, and a ticket title full of shell characters (a quote, `$(id)`, backticks, a semicolon) went through safely because the SQL passes it base64-encoded. It works. It is also the place where one string concatenation turns into command injection, so it needs the same care as `subprocess` with `shell=True`.

### What the 33 checks showed

31 answers had the same status on both. The two that differ are strictness: Quack API accepted `"title": 12345` and `"tags": [1, {"a": 2}]` and stored them as strings. Pydantic rejects both. There is no strict mode for inferred parameters short of adding a JSON Schema.

A request with four bad fields got all four errors in one 422 on both servers. The Quack API messages name DuckDB types (`Input should be a valid ENUM('low', 'normal', 'high')`, `Input should be a valid VARCHAR[]`) and every type failure has the type `type_error`, where Pydantic gives `enum`, `list_type`, `int_parsing`. A client that switches on the error type will notice.

### Speed, roughly

Same 4-core cloud machine, both servers writing one audit row per request, a Python load client that is itself a bottleneck. Treat these as a sanity check, not a benchmark.

| Request | FastAPI, 16 clients | Quack API, 16 clients | FastAPI, 1 client (median) | Quack API, 1 client (median) |
|---|---|---|---|---|
| Get one ticket | 311 req/s | 508 req/s | 4.6 ms | 6.4 ms |
| List 20 tickets | 259 req/s | 479 req/s | 4.9 ms | 8.8 ms |
| Create a ticket | 201 req/s | 278 req/s | 5.5 ms | 10.7 ms |
| Rejected with 422 | 249 req/s | 532 req/s | 4.4 ms | 6.1 ms |

Under load Quack API is ahead, because 32 real threads beat one Python process. One request at a time it is behind. I measured why: a bare route costs about 2 ms here, and each SQL middleware adds 1.2 to 2 ms, because every statement is planned by an engine built for large queries. A point lookup is not where DuckDB wins. An aggregate is: a route on one DuckDB asking a second DuckDB over the Quack protocol to scan 50 million rows answered in about 100 ms.

## What you lose

These are the answers to "are there any downsides". Each one was reproduced on DuckDB 2.0.1 with the build at `7281e02`, and items 3, 4 and 5 also on the community build `01a72e2`.

1. **Write conflicts are 500s.** Shown above. This is the one that decides whether a service can move. Anything with a counter, a balance, a status that two people can change, or a queue claimed over plain `UPDATE` needs a retry in every client or a rule that writes are serialized.
2. **Database constraints are 500s, and they talk.** `CHECK (length(title) BETWEEN 3 AND 120)` on the table does not validate the request. It answers `500 {"detail":"Constraint Error: CHECK constraint failed on table \"tickets\" with expression CHECK(…)"}`. A duplicate key answers 500 with the key value in it. So length and range rules are written twice after all, once as `PARAM … MIN_LENGTH` for the 422 and once as the constraint. "The database is the validator" is true for types and false for constraints.
3. **Error bodies leak.** A bad enum in a query string returned a 422 whose message contained the handler's SQL text. Every 500 returns the raw DuckDB error. FastAPI returns `Internal Server Error` and logs the rest.
4. **The generated OpenAPI document can be invalid JSON.** `PARAM priority DEFAULT 'normal'` on an enum column emits `"default":normal` without quotes, so no client generator can read the spec. The cause is the non-text branch at `src/quackapi_openapi.cpp:414`. The spec also lists JSON body fields as query parameters and does not list enum values.
5. **Timestamps are not RFC 3339.** Responses carry `2026-12-22 22:47:43.358923+00` while the spec promises `date-time`. Lenient parsers accept it. Strict ones do not.
6. **Three ways to start a broken server without an error.** The DuckDB CLI keeps going after a failed statement unless you pass `-bail`, so a script with one bad route starts serving the rest (I did this). Routes, auth, queues and middleware are not stored in the database file, so a restart without the script serves nothing. And a second server on a port that is already in use starts happily: I had two processes on one port, and requests alternated between the new routes and 404s from the old ones.
7. **One process, one writer.** The two-process shape works (tested: front process with the routes, second DuckDB with the data, joined by `quack_query`). It scales the heavy reads. It does not give a second copy of the service.
8. **The newest build is hard to get.** `INSTALL quackapi FROM community` gave `01a72e2`, not the current `7281e02`. The author's own extension repository has no Linux build (404 in CI). shellfs and cronjob come from another repository again. Every extension is native code with the full rights of the process.
9. **Small gaps that cost time.** No auth-only group (a group needs a path prefix, so `REQUIRE` is repeated on every route). `PARAM` cannot name an enum type. A JSON column is returned as a quoted string unless cast to `VARIANT`. `BODY TYPE` requires every key and reports errors against the whole body, not the field. `cron()` with constant arguments registers a job twice.

## What routes make possible that a framework does not

These follow from the route body being a query, and a query being able to reach anything.

- **A route over any source DuckDB can attach.** Postgres, Parquet on object storage, another DuckDB over the Quack protocol, or all three joined in one statement. That is an API gateway or a backend-for-frontend with no service code.
- **Every route is also a data export.** The same route answers JSON, CSV, NDJSON, Arrow or Parquet by `Accept` header. A calling DuckDB gets real types back, not JSON numbers.
- **Wrap any command as a typed endpoint.** A legacy script, a CLI, a model call in Python: stdout is parsed into typed columns, and the route gets validation, auth, rate limits and docs for free. This is the cheapest way I know to put an old script behind an API.
- **Authorization at the data, not at the handler.** A row policy written once applies to routes nobody has written yet.
- **Routes generated from data.** Routes are created by statements, and statements can be generated by a query. One route per table, per tenant or per feature flag is a `SELECT` over a config table. `CREATE API FOR TABLE` is the built-in case.
- **Operations as queries.** The access log, the audit table, the job queue and the cron list are tables beside the business data. "Which API key caused the most 422s on high-priority tickets this week" is one join. A status page is a route.
- **Requests as test data.** Because a request can be replayed in-process with `quackapi_request`, a logged day of traffic is a regression suite: replay it against the new routes and diff the answers. I did not build this. It is about twenty lines.
- **An agent can add an endpoint safely.** One statement, checked against the schema when it is created, testable without a socket, live without a deploy. duckstack uses it this way: its routes hand out worktrees to coding agents, accept async SQL jobs and serve an MCP endpoint.
- **Read another framework's code as rows.** `quack_from_routes('fastapi', path)` lists a FastAPI, Express, Rails or Gin app's routes and models. That is a migration inventory and a cross-repository API linter.

## Where I would and would not use it

I would use it today for internal tools, data products, dashboards and their APIs, read-heavy services over analytical data, agent tooling, and anything where the alternative is a FastAPI service that is 80% glue around queries.

I would not yet use it for a service where two users edit the same record, where the company requires OIDC, or where the service must survive losing a machine.

## What I would fix first

In order of how much each one blocks adoption by someone like me:

1. Map write conflicts and constraint violations to 409 or 422, with an option to retry a conflicted handler.
2. A production switch that stops error bodies from carrying SQL and database messages.
3. The OpenAPI defects: quoted defaults, body fields as a request body, enum values.
4. Fail to start when the port is taken, and make the startup script strict by default.
5. A handler that can hold several statements in one transaction.
6. RFC 3339 timestamps and an opt-in strict mode for inferred types.
7. A public Linux build of the current source.

## What I did not test

Row access and masking policies, JWT, WebSocket and SSE streams, GraphQL, the framework importers, TLS behind a proxy, memory limits under load, and anything on macOS or Windows. Statements about those come from this repository's docs and tests.
