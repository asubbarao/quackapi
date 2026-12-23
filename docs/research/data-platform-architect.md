# Quack API as a data platform

2026-12-23. Reviewed as a platform architect would, deciding whether to build on it. Tested on DuckDB 2.0.1.

## Verdict

Quack API is worth building on, and the reason is not the HTTP server. It is `quackapi_selfdispatch(sql)`: a function that takes SQL as a value, runs it on its own connection and returns the result as rows. Inside one SELECT you can generate statements from data, run them in parallel, and feed each answer to the next step. Those statements can be queries, DDL, transactions, shell commands, network calls or file changes.

I ran one statement that read the catalog, called ten APIs, built and updated ten tables in ten transactions, wrote ten files, changed their permissions, had Python read them, and joined the results. It took about 0.4 seconds, and each API call alone took 0.3.

None of the systems I compared ships this. Postgres can do the same list after a superuser writes three small Python functions, but it ran the steps one at a time and took 3.4 seconds, 3 of them waiting for the APIs.

Use it when one DuckDB can own the data: internal platforms, data products, agent tools, automation. The same power is the main risk, so keep it away from untrusted input. The README still calls the extension experimental.

## What one statement can do

Each step below reads the receipt of the step before it, so the order is guaranteed:

```sql
WITH made AS MATERIALIZED (
  SELECT quackapi_selfdispatch('CREATE TABLE st AS SELECT range AS a FROM range(100000)').status AS s
), altered AS MATERIALIZED (
  SELECT quackapi_selfdispatch(CASE WHEN s = 200
    THEN 'ALTER TABLE st ADD COLUMN b INTEGER DEFAULT 7' END).status AS s FROM made
), asked AS MATERIALIZED (
  SELECT quackapi_selfdispatch(CASE WHEN s = 200
    THEN 'SELECT count(*) AS n, sum(b)::BIGINT AS total FROM st' END).rows[1] AS answer FROM altered
), dropped AS MATERIALIZED (
  SELECT answer, quackapi_selfdispatch(CASE WHEN answer IS NOT NULL
    THEN 'DROP TABLE st' END).status AS s FROM asked
)
SELECT answer.n::BIGINT AS n, answer.total::BIGINT AS total, s AS dropped FROM dropped;
```

DuckDB 2.0.1 cannot do this alone. It accepts INSERT, UPDATE, DELETE and COPY inside a CTE, but refuses CREATE, ALTER and DROP.

| Test, each a single SQL statement | Result |
| --- | --- |
| The full program described above | 0.40 to 0.47 s in six runs |
| 10 calls to an API that takes 0.3 s | 0.30 s. 100 calls took 2.0 s with 4 threads and 1.3 s with 16 |
| 10 dispatched statements that each call that API | 1.7 s with 4 threads, 0.35 s with 16 |
| 10,000 small dispatched statements | 1.3 s with 4 threads, 0.8 s with 16 |
| 100 other routes, run in process | 0.06 s |
| A dispatched transaction whose second insert fails | Rolled back, no rows left |
| Three dispatched statements, the second one broken | 200, 422, 200. The failure is a row, and the others finish |
| 16,230 files, with the reader chosen by a CASE on file type | 5.5 s with 16 threads, 9 files unreadable. An earlier run with 4 threads hit the 30 s query limit |

The file test used DuckDB's `glob`, because `hostfs` had no build for DuckDB 2.0.1 in either repository I tried.

### Running steps in order

Rows are dispatched in parallel by default, which is what makes fan-out fast. For steps that depend on each other, one setting makes them run one after another:

```sql
SET quackapi_selfdispatch_max_threads = 0;

WITH steps AS (
  SELECT * FROM unnest([
    'CREATE TABLE st(a INTEGER)',
    'INSERT INTO st SELECT range FROM range(100000)',
    'ALTER TABLE st ADD COLUMN b INTEGER DEFAULT 7',
    'SELECT count(*) AS n, sum(b) AS total FROM st',
    'DROP TABLE st'
  ]) WITH ORDINALITY AS t(sql, step)
), done AS MATERIALIZED (
  SELECT array_agg(quackapi_selfdispatch(sql) ORDER BY step) AS receipts FROM steps
)
SELECT step, r.status, r.rows FROM done, unnest(receipts) WITH ORDINALITY AS u(r, step) ORDER BY step;
```

With the setting, this five-step program succeeded in 20 of 20 runs, and 20,000 dispatched inserts kept their order. With the default it failed in 20 of 20, because later steps started before the table existed. The rows run in the order they arrive, so sort them first if they come from a table: `FROM (FROM steps ORDER BY step)`. Unsorted rows failed even with `ORDER BY` inside `array_agg`.

Two forms keep order at any setting: join the steps into one dispatch with `string_agg(sql, '; ' ORDER BY step)`, or chain CTEs as above.

## Can anything else do this?

The test is one composable statement, with each result usable as rows by the next step.

| System | Shell, network, files | DDL and transactions inside a SELECT | Verdict |
| --- | --- | --- | --- |
| **Quack API with shellfs** | Yes. Ran in parallel | Yes, each dispatch has its own transaction | **All of it, from published extensions** |
| Postgres 16 (run) | Not built in. `COPY ... PROGRAM` runs shell but is a separate statement | Refuses CREATE in a CTE | **Closest.** Three superuser functions in Python matched the list, on a different machine. They ran one at a time, and one failure undid everything |
| Omnigres (docs) | HTTP server and client, file reads and writes, Python inside Postgres. No chmod function found | As Postgres | The nearest product. Should match with the same kind of custom function. Not run |
| ClickHouse 27.1 (run) | Reads files only in its own folder, and refused `chmod` because it runs only scripts installed on the server | Refuses CREATE in a CTE | Not as shipped. With an installed script that runs whatever it is sent, shell and DDL both worked |
| SQL Server (docs) | `xp_cmdshell` returns text rows and is off by default. REST calls are a stored procedure | Functions cannot change data or use dynamic SQL | Has the pieces, but as separate procedure calls. Not run |
| Datasette (docs) | Not built in | Saved queries over SQLite | No |
| Bash | Yes | Through a database client | Runs every step, but passes text. There are no typed rows, joins, transactions or planner across the steps |

So the claim that holds: **no system I checked ships one composable SQL statement that covers shell, parallel network calls, DDL, DML, introspection and file changes. Quack API with shellfs does.** "Nothing else could ever do it" goes too far, because Postgres can be extended to.

HTTP endpoints defined in SQL are older: SQL Server had them in 2005, Oracle has ORDS, Omnigres serves HTTP from inside Postgres, and ClickHouse added `CREATE HANDLER` in August 2026. None of them pairs that with self-dispatch. PostgREST and Hasura generate an API from outside the database.

## What new things a route makes possible

- **Programs as data.** Store steps in a table, generate more from the catalog, and run them with one query. Every receipt stays a row you can filter, join and save.
- **A route made of routes.** One statement ran 100 other routes in process, with no HTTP and no worker threads used.
- **Fan-out and fan-in.** Call many APIs at once, then join the answers with your tables before replying.
- **A reader per file.** Walk a folder and let a CASE pick `read_csv`, `read_json` or `read_text` for each path, with different options for each.
- **Save and enqueue together.** `quackapi_enqueue` commits separately. A dispatch that wraps the insert and an insert into `quackapi_jobs` in BEGIN and COMMIT kept both or neither.
- **A service that changes itself.** An agent can propose a route, have the database check it, and replace it without a restart.
- **Work on a schedule.** `SCHEDULE` on a route plus the cronjob extension runs any of this on a timer.

## The problems HTTP servers have most often

I read GitHub's monthly availability reports for July to October 2026 as one public sample of what breaks a large service. It has 22 incidents. The grouping is mine, and an incident can count twice.

| Problem | Evidence | Does Quack API help? |
| --- | --- | --- |
| The shared database or its connections are overloaded | 7 of 22 incidents | **Partly.** For data DuckDB owns there is no network hop and no pool to exhaust. The limit moves to the server's threads, 32 by default. An attached Postgres still has a pool. |
| A deploy, setting or schema change breaks the service | 7 of 22 | **Partly.** A route that cannot run is refused with a 422 and the old one keeps serving. Renaming a column under a live route is still allowed, and the route then answers 500. |
| Retries and reconnects keep an overload going | 5 of 22. A study of 21 such failures found retries sustaining more than half | **Partly.** A route can have a rate limit per caller that answers 429 with a retry time. Idle connections are a setting: see the measurements. When the whole server is full it closes connections instead of answering 503. |
| A provider you call goes down | 4 of 22 | **Partly.** A failed call comes back as a row, so the other calls finish. Outbound calls hold a thread while they wait. The built-in durable queue lets a route answer first and do the work later. |
| An expired or wrong credential | 2 of 22 | **No.** |
| API docs are incomplete or out of date | Top blocker for 49.7% of 8,953 people in Postman's 2026 survey | **Yes, with a bug.** Response columns come from the prepared query, so they cannot drift. POST body fields are currently documented as query parameters. |
| Broken login and access checks | Broken authentication was 23.5% and object-level access 12.5% of 200 API vulnerabilities | **Partly.** Row policies are written once and fail closed. Tokens are HS256 only, with no OpenID Connect. A route that runs shell or raw SQL sits outside that protection. |
| The same type is written three times (model, validator, SQL) | Common experience, no figure found | **Yes.** This is its clearest gain. |

### Is "it is a valid database query" enough validation?

It is a strong check on the handler and a partial check on the request. When the route is created, DuckDB proves that the tables, columns and types exist. When a request arrives, wrong types, missing fields, enums and ranges give a proper 422 that lists every error.

It does not prove three things: that the caller may see the row, that the query is affordable, or that the data obeys your constraints. A CHECK, foreign key or primary key violation currently returns 500 and shows the constraint text. PostgREST returns 409 for the last two. The check at creation also goes stale when a table changes later.

## Architectures that work

```mermaid
flowchart LR
  B[Browsers and apps] --> P[TLS proxy: sign-in, rate limits, timeouts]
  P --> F[Front DuckDB with Quack API: routes, small tables]
  F -- "Quack protocol" --> W[Worker DuckDB: large tables and scans]
  F -- "queue" --> J[Shell and Python jobs, separate process]
  W --> L[(Parquet or lake)]
```

| Setup | Use it for | What to know |
| --- | --- | --- |
| One process | Internal tools, dashboards, up to a few thousand small reads a second | One process owns the file. A second one cannot open it, so a restart is a short outage |
| Front plus worker over Quack | Keeping heavy scans and their crashes away from the front | I killed the worker: small reads kept working, scans failed in 2 ms, and recovery needed no front restart |
| Several fronts over published files | Read scaling | Each front reads its own copy or the same Parquet. Not measured here |
| Airport (Arrow Flight) beside it | Offering live tables to other DuckDB users | You write the Flight server yourself, and browsers cannot call it |
| Columnar results to the page | Pages that filter and chart without a request per click | Send Arrow or Parquet once and query it in the browser |

Your idea of a second DuckDB that does the number crunching works. On one machine it gives you isolation, not speed: each call cost 30 to 50 ms extra, and both processes share the same cores. The gain in speed comes from putting the worker on its own machine. DuckDB calls the Quack protocol beta and says it may still change, so pin both sides to one version.

## What I measured

Setup: a GitHub Actions machine with 4 cores and 16 GB, DuckDB 2.0.1 and the published extensions. FastAPI with Pydantic queried the same DuckDB file. The load generator ran on the same machine. Main figures come from the second of two runs, and throughput in the two agreed within about 25%.

**Small reads while four clients run full scans** (200 reads a second, 99th percentile; about 2.6 ms with no scans):

| Setup | Run 1 | Run 2 |
| --- | --- | --- |
| Quack API, one core per query | 5.9 ms | 7.5 ms |
| Front plus worker, worker leaves one core free | not run | 10.6 ms |
| Front plus worker | not run | 14.4 ms |
| Quack API, defaults | 7.9 ms | 15.1 ms |
| FastAPI, 1 process | 14.5 ms | 21.4 ms |
| FastAPI, 4 processes | 17.9 ms | 25.5 ms |

**Requests per second:**

| Request | Clients | Quack API | FastAPI, 1 process | FastAPI, 4 processes |
| --- | --- | --- | --- | --- |
| Hello | 1 | 2,676 | 5,956 | 5,755 |
| Hello | 32 | 10,278 | 7,086 | 18,069 |
| One row by key | 1 | 1,140 | 1,351 | 1,347 |
| One row by key | 32 | 3,498 | 1,889 | 3,705 |
| 1,000 rows | 32 | 562 | 254 | 432 |
| Group 20M rows | 32 | 33 | 28 | 25 |

One Quack API process does about the work of four FastAPI processes on real queries. For a single client it is slower, because every request opens a connection and prepares its SQL again. The larger wins in the repository's older benchmark compared it with FastAPI over Postgres, which is a different question.

**Other results:**

| Test | Result |
| --- | --- |
| Memory, limit set to 1 GB | Process peaked at 1.15 GB with four 20M-group queries, and at 1.09 GB with 32 clients each taking 100,000 rows. Nothing failed |
| Inserts, one row each | 1,020 a second from 1 client, 2,436 from 8, 2,256 from 32. FastAPI: 981, 1,857, 1,695 |
| Eight clients updating the same row | 77% of requests returned 500. FastAPI on DuckDB: 76%. This is DuckDB's write conflict, but nothing in Quack API retries it |
| 100 route replacements under load | 9,606 requests, none failed |
| Idle connections, default settings | 31 idle: next request took 0.9 ms. 32 idle: 10 s, because each connection holds one of 32 workers |
| Idle connections, `worker_threads := 1024, keep_alive_timeout_sec := 2` | 1,000 idle: next request took 1.5 ms. Throughput did not drop |
| Route that starts a shell command | 420 a second from 1 client, 976 from 32 |
| Route that starts Python | 36 a second from 1 client, 88 from 32 |

**Less code.** For these seven routes Quack API needed 9 lines and 800 characters, against 51 lines and 1,656 characters in FastAPI. That is about half, so your 30% is believable. Expect the gap to shrink once routes carry sign-in, branching and calls to other services.

**Not measured:** a worker on a second machine, Airport, an attached Postgres, long-lived streams, and memory over days.

## What you lose

You do lose things. Worst first:

1. **Isolation between traffic and data.** One process holds the HTTP server, the database, every extension and any shell command. A crash or a memory spike takes all of them down.
2. **Replicas and rolling restarts.** One process can write a DuckDB file. Availability depends on how fast you can restart.
3. **A single transaction.** Each dispatch commits on its own. If the outer statement fails later, the earlier steps stay done, and a dispatch cannot see the caller's uncommitted rows.
4. **Safety against injected input.** Self-dispatch runs text as SQL with the full rights of the process, so quote every value. It also skips a route's sign-in rule and rate limit. A value pasted into a command ran a second command as the server's user in my test. Shell routes belong in another process, with only fixed commands. With `enable_external_access` off, DuckDB refused to run commands and the other routes kept working.
5. **Tenant isolation.** Policies protect routes, not the database. While any row policy is active, self-dispatch answers 403, so today you choose between the two. For customers who must not see each other's data, use a file and a process per customer.
6. **Hard limits.** `memory_limit` covers DuckDB's own buffers and not the whole process, so cap the container too. The query timeout asks a query to stop, and some calls ran past it.
7. **Easy upgrades.** Each build works with exactly one DuckDB version, and every other extension must match. During this work, shellfs turned out to have left the community repository for DuckDB 2.0: the usual install succeeds and loading it fails.
8. **The usual tools.** No ecosystem of ready-made middleware, few people who know it, weaker debuggers and tests for SQL than for Python, and no TLS or OpenID Connect built in.

One downside is smaller than it looks. The repository has a bridge that writes the FastAPI version of a route, so leaving is possible.

## What to fix first

1. Raise the default `worker_threads` and shorten the default keep-alive. The settings exist and work, but 32 silent clients is a low default. When full, answer 503 with a retry time.
2. Return 409 or 400 for constraint violations and write conflicts, and keep engine text out of replies.
3. Check every route again after a schema change, and refuse or report the ones that broke.
4. Document POST bodies as bodies in OpenAPI.
5. Give shell and other slow routes their own small limit, so they cannot use every thread.
6. Document `quackapi_selfdispatch_max_threads = 0` as the way to run dependent steps in order.
7. Publish which DuckDB and extension versions were tested together, and test the next DuckDB release before it ships.

Keep one benchmark in CI: small reads arriving on a fixed clock while scans run. Tests where each client waits for its answer hide the delays users feel. That test, the one-statement program and its Postgres and ClickHouse versions are in [bench/architecture](../../bench/architecture/README.md), with the raw results.

## Sources

- GitHub availability reports, 2026: [July](https://github.blog/news-insights/company-news/github-availability-report-july-2026/), [August](https://github.blog/news-insights/company-news/github-availability-report-august-2026/), [September](https://github.blog/news-insights/company-news/github-availability-report-september-2026/), [October](https://github.blog/news-insights/company-news/github-availability-report-october-2026/)
- [Metastable failures in the wild](https://www.usenix.org/publications/loginonline/metastable-failures-wild), USENIX
- [2026 State of the API](https://blog.postman.com/the-2026-state-of-the-api-report-agents-are-in-production-and-most-apis-arent-ready.md), Postman
- [Most common API vulnerabilities in 2026](https://nordicapis.com/the-5-most-common-api-vulnerabilities-in-2026/), Nordic APIs, citing 42Crunch
- [Postgres COPY](https://www.postgresql.org/docs/current/sql-copy.html), [ClickHouse executable](https://clickhouse.com/docs/engines/table-functions/executable), [SQL Server xp_cmdshell](https://learn.microsoft.com/en-us/sql/relational-databases/system-stored-procedures/xp-cmdshell-transact-sql?view=sql-server-ver17), [limits of SQL Server functions](https://learn.microsoft.com/en-us/sql/relational-databases/user-defined-functions/create-user-defined-functions-database-engine)
- Omnigres: [HTTP server](https://docs.omnigres.org/omni_httpd/intro/), [HTTP client](https://docs.omnigres.org/omni_httpc/reference/), [files](https://docs.omnigres.org/omni_vfs/reference/), [Python](https://docs.omnigres.org/omni_python/intro/)
- [ClickHouse CREATE HANDLER](https://clickhouse.com/docs/reference/statements/create/handler.md)
- [SQL Server native XML web services](https://learn.microsoft.com/hu-hu/previous-versions/sql/sql-server-2008-r2/cc280436(v=sql.105)), deprecation notice
- [Oracle REST Data Services](https://docs.oracle.com/en/database/oracle/oracle-rest-data-services/25.2/orddg/ORDS-reference.html), [PostgREST errors](https://docs.postgrest.org/en/v14/references/errors.html), [Hasura DuckDB connector](https://hasura.io/docs/3.0/reference/connectors/duckdb/), [Datasette queries](https://docs.datasette.io/en/latest/sql_queries.html)
- DuckDB extensions: [httpserver](https://query.farm/products/extensions/httpserver/), [Airport](https://airport.query.farm/server_catalog_integration.html), [DuckFlight](https://duckdb.org/community_extensions/extensions/duckflight.html), [shellfs](https://query.farm/products/extensions/shellfs/)
- [Quack remote protocol](https://duckdb.org/2026/05/12/quack-remote-protocol.html), its [FAQ](https://duckdb.org/quack/faq.html), and [Securing DuckDB](https://duckdb.org/docs/2.0/operations_manual/securing_duckdb/overview.html)
