# Quack API as a data platform

2026-12-22. Reviewed as a platform architect would, deciding whether to build on it. Tested on DuckDB 2.0.1.

## Verdict

Build on Quack API when one DuckDB can own the data and most requests are reads: internal analytics, data products, dashboards, agent tools and local-first apps. Do not yet make it the public front door of a system with many writers, untrusted callers or several server replicas.

It removes a layer that causes real work: the types, the validation, the documentation and the query live in one statement, and the database refuses that statement if it cannot run. On the same DuckDB file it is not generally faster than FastAPI. Its measured gains are less code, no reads lost during a deploy, and steadier small reads while big scans run.

The largest fault I found is small to describe and urgent to fix: 32 clients that hold a connection open and say nothing stop the server for 10 seconds, health check included. More `worker_threads`, a shorter keep-alive or a proxy in front reduces it. The README itself still calls the extension experimental and says not to expose it with production data.

## The problems HTTP servers have most often

I read GitHub's monthly availability reports for July to October 2026 as one public sample of what breaks a large service. It has 22 incidents. The grouping is mine, and an incident can count twice.

| Problem | Evidence | Does Quack API help? |
| --- | --- | --- |
| The shared database or its connections are overloaded | 7 of 22 incidents | **Partly.** For data DuckDB owns there is no network hop and no pool to exhaust. The limit moves to 32 server threads. An attached Postgres still has a pool. |
| A deploy, setting or schema change breaks the service | 7 of 22 | **Partly.** A route that cannot run is refused with a 422 and the old one keeps serving. Renaming a column under a live route is still allowed, and the route then answers 500. |
| Retries and reconnects keep an overload going | 5 of 22. A study of 21 such failures found retries sustaining more than half | **Partly.** A route can have a rate limit per caller that answers 429 with a retry time. When the whole server is full it closes connections instead of answering 503, and idle connections hold threads. |
| A provider you call goes down | 4 of 22 | **Mostly no.** Outbound calls hold a thread while they wait. The built-in durable queue lets a route answer first and do the work later. |
| An expired or wrong credential | 2 of 22 | **No.** |
| API docs are incomplete or out of date | Top blocker for 49.7% of 8,953 people in Postman's 2026 survey | **Yes, with a bug.** Response columns come from the prepared query, so they cannot drift. POST body fields are currently documented as query parameters. |
| Broken login and access checks | Broken authentication was 23.5% and object-level access 12.5% of 200 API vulnerabilities | **Partly.** Row policies are written once and fail closed. Tokens are HS256 only, with no OpenID Connect. A route that runs shell or raw SQL sits outside that protection. |
| The same type is written three times (model, validator, SQL) | Common experience, no figure found | **Yes.** This is its clearest gain. |

### Is "it is a valid database query" enough validation?

It is a strong check on the handler and a partial check on the request. When the route is created, DuckDB proves that the tables, columns and types exist. When a request arrives, wrong types, missing fields, enums and ranges give a proper 422 that lists every error.

It does not prove three things: that the caller may see the row, that the query is affordable, or that the data obeys your constraints. A CHECK, foreign key or primary key violation currently returns 500 and shows the constraint text. PostgREST returns 409 for the last two. The check at creation also goes stale when a table changes later.

## Is it the first server where HTTP and the database are the same?

No, not as stated. SQL-defined endpoints have been built before:

| System | What it did | How Quack API differs |
| --- | --- | --- |
| SQL Server 2005 to 2008 | `CREATE ENDPOINT` served SOAP from the database. Deprecated in 2008 in favour of an application layer | JSON, typed parameters, OpenAPI, embedded engine |
| Omnigres [omni_httpd](https://docs.omnigres.org/omni_httpd/intro/) | An HTTP server inside Postgres. The closest older relative | An analytical engine that runs from one file, with request types and OpenAPI declared on the route |
| Oracle REST Data Services | Handlers defined in SQL, PL/SQL or JavaScript | ORDS runs as a separate server |
| ClickHouse 26.8, August 2026 | `CREATE HANDLER` with typed parameters, replicated across a cluster | ClickHouse does not check the query at creation. Quack API's repository history starts in July 2026 |
| PostgREST, Hasura | An API generated from the schema | Separate process. Quack API routes are written, not generated |
| Datasette | Saved queries over SQLite as JSON | Parameters are untyped strings |
| DuckDB httpserver extension | Accepts SQL over HTTP | No named routes, validation or OpenAPI |
| DuckFlight extension | Users, TLS, sign-in and several protocols inside DuckDB | A database server for SQL clients, not an application framework |

A claim that holds up, as far as I could find: **Quack API is the first to put a FastAPI-class framework inside an embedded analytical database.** Typed parameters, 422 errors, OpenAPI, auth, row policies, queues and streams are all SQL statements, checked when created. A handler can call anything DuckDB can: a Parquet file, a Postgres table, another DuckDB or a shell command.

SQL Server's history is the warning. It lost to application servers because teams needed logic, identity and scaling outside the database. The same pressure will come here.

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
| 31 idle connections, then 32 | Next request took 0.9 ms, then 9,982 ms |
| Route that starts a shell command | 420 a second from 1 client, 976 from 32 |
| Route that starts Python | 36 a second from 1 client, 88 from 32 |

**Less code.** For these seven routes Quack API needed 9 lines and 800 characters, against 51 lines and 1,656 characters in FastAPI. That is about half, so your 30% is believable. Expect the gap to shrink once routes carry sign-in, branching and calls to other services.

**Not measured:** a worker on a second machine, Airport, an attached Postgres, long-lived streams, and memory over days.

## What new things a route makes possible

Because a handler is any query DuckDB can run, a route can be:

- **A join across systems.** One statement reads Postgres, a Parquet file and a web page, and returns typed JSON.
- **A command-line tool with an API.** `read_csv('python3 score.py |')` becomes a documented, typed endpoint. Suited to internal use.
- **A route made by a route.** Deploying is a SQL statement, so an agent can propose an endpoint, have the database check it, and replace it without a restart.
- **A queryable service.** Routes, jobs and logs are tables, so "which routes read this column?" can be a query.
- **An API that ships in a file.** A test or a customer can run the whole service on a laptop with its data.
- **Work accepted now and done later.** The route puts a job in a durable queue in the same database, with no Redis or broker to run. `quackapi_enqueue` commits separately from the route's own write, so the two are not yet all-or-nothing.

## What you lose

You do lose things. Worst first:

1. **Isolation between traffic and data.** One process holds the HTTP server, the database, every extension and any shell command. A crash or a memory spike takes all of them down.
2. **Replicas and rolling restarts.** One process can write a DuckDB file. Availability depends on how fast you can restart.
3. **Protection against slow clients.** Each connection holds one of 32 threads by default, even while silent.
4. **Safe defaults around shell routes.** A value pasted into a command ran a second command as the server's user in my test. Shell routes belong in another process, with only fixed commands. With `enable_external_access` off, DuckDB refused to run commands and the other routes kept working.
5. **Tenant isolation.** Policies protect routes, not the database. Raw SQL and shell routes run with the full rights of the process. For customers who must not see each other's data, use a file and a process per customer.
6. **Hard limits.** `memory_limit` covers DuckDB's own buffers and not the whole process, so cap the container too. The query timeout asks a query to stop, and some calls ran past it.
7. **Easy upgrades.** Each build works with exactly one DuckDB version, and every other extension must match. During this work, shellfs turned out to have left the community repository for DuckDB 2.0: the usual install succeeds and loading it fails.
8. **The usual tools.** No ecosystem of ready-made middleware, few people who know it, weaker debuggers and tests for SQL than for Python, and no TLS or OpenID Connect built in.

One downside is smaller than it looks. The repository has a bridge that writes the FastAPI version of a route, so leaving is possible.

## What to fix first

1. Stop an idle connection from holding a thread, and keep one thread free for the health check. When full, answer 503 with a retry time.
2. Return 409 or 400 for constraint violations and write conflicts, and keep engine text out of replies.
3. Check every route again after a schema change, and refuse or report the ones that broke.
4. Document POST bodies as bodies in OpenAPI.
5. Give shell and other slow routes their own small limit, so they cannot use every thread.
6. Let `quackapi_enqueue` join the route's transaction.
7. Publish which DuckDB and extension versions were tested together, and test the next DuckDB release before it ships.

Keep one benchmark in CI: small reads arriving on a fixed clock while scans run. Tests where each client waits for its answer hide the delays users feel. That test is now in [bench/architecture](../../bench/architecture/README.md), with the raw results.

## Sources

- GitHub availability reports, 2026: [July](https://github.blog/news-insights/company-news/github-availability-report-july-2026/), [August](https://github.blog/news-insights/company-news/github-availability-report-august-2026/), [September](https://github.blog/news-insights/company-news/github-availability-report-september-2026/), [October](https://github.blog/news-insights/company-news/github-availability-report-october-2026/)
- [Metastable failures in the wild](https://www.usenix.org/publications/loginonline/metastable-failures-wild), USENIX
- [2026 State of the API](https://blog.postman.com/the-2026-state-of-the-api-report-agents-are-in-production-and-most-apis-arent-ready.md), Postman
- [Most common API vulnerabilities in 2026](https://nordicapis.com/the-5-most-common-api-vulnerabilities-in-2026/), Nordic APIs, citing 42Crunch
- [ClickHouse CREATE HANDLER](https://clickhouse.com/docs/reference/statements/create/handler.md)
- [SQL Server native XML web services](https://learn.microsoft.com/hu-hu/previous-versions/sql/sql-server-2008-r2/cc280436(v=sql.105)), deprecation notice
- [Oracle REST Data Services](https://docs.oracle.com/en/database/oracle/oracle-rest-data-services/25.2/orddg/ORDS-reference.html), [PostgREST errors](https://docs.postgrest.org/en/v14/references/errors.html), [Hasura DuckDB connector](https://hasura.io/docs/3.0/reference/connectors/duckdb/), [Datasette queries](https://docs.datasette.io/en/latest/sql_queries.html)
- DuckDB extensions: [httpserver](https://query.farm/products/extensions/httpserver/), [Airport](https://airport.query.farm/server_catalog_integration.html), [DuckFlight](https://duckdb.org/community_extensions/extensions/duckflight.html), [shellfs](https://query.farm/products/extensions/shellfs/)
- [Quack remote protocol](https://duckdb.org/2026/05/12/quack-remote-protocol.html), its [FAQ](https://duckdb.org/quack/faq.html), and [Securing DuckDB](https://duckdb.org/docs/2.0/operations_manual/securing_duckdb/overview.html)
