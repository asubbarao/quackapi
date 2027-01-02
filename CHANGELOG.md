# Changelog

What changed for people who use quackapi, newest first. Numbers in brackets are pull requests.

## Not released yet

### Fixed

- `quackapi_selfdispatch` over the rows of a query often ran one statement less at once than DuckDB has threads: one after
  another with two threads.
- What the rules of a MySQL or SQLite table refuse answered 500. A duplicate key and, in MySQL, a foreign key answer 409
  now, `NOT NULL` and `CHECK` 422, as for a table of DuckDB. `NOT NULL` in PostgreSQL names the column.
- A body that is the file of a `PARAM ... FILE` answered 500 when its `Content-Type` held bytes that are not UTF-8 after
  the media type. The file arrives, and its `content_type` is NULL.
- The fields of a route in GraphQL were `Int` for numbers that do not fit it, such as the `sum()` of whole numbers. They
  are `BigInt`, and have the format `bigint` or `uint64` in the OpenAPI document.

## 0.4.1 (2026-12-31)

For DuckDB 2.0.0 and 2.0.1. The builds of 0.2.2 and 0.3.0 failed in the community repository and 0.4.0 was not sent, so
`INSTALL quackapi FROM community` goes from 0.2.1 to this version.

### Fixed

- An `ASYNC` handler that writes and runs longer than `query_timeout_ms` (30 seconds) lost its writes: the job was `done`
  and gave its rows back, but nothing was stored. A job has the limit of its `ASYNC` clause now, and is `done` only when
  what it wrote is stored.
- A request whose time ran out while it waited for `quackapi_get` or `quackapi_post` could answer 200 with a `status` of
  0 instead of 504, because the call gave up in the last millisecond before the request's deadline. The test of this
  stopped the community build of 0.3.0.
- On macOS, `quackapi_run` with input for a program that ends without reading it could end the whole server.
- 0.4.0 did not compile on Windows.

## 0.4.0 (2026-12-31)

For DuckDB 2.0.0 and 2.0.1.

### Security

- Calls over `https://` to an identity provider (`JWKS`, `CREATE LOGIN`, assistants that name themselves by an address),
  `public_only` calls and webhooks work with DuckDB 2.0's `httpfs`. It refused each of them, because of how quackapi
  asked it to check the certificate. The certificate is still always checked.
- An answer over `https://` from a provider or an assistant's address is cut off at its limit. It used to be read into
  memory whole, so a stranger's address could fill the server's memory.
- A `GET` route whose SQL writes inside a `WITH` (`WITH x AS (INSERT … RETURNING …) SELECT …`) is treated as a write
  everywhere: `CACHE` refuses it, and the write is undone when the answer cannot be sent. MCP tools are marked read-only
  only when their SQL also calls no function that could do more than read, such as `quackapi_run`.
- **Calls to other services**: a redirect to another host takes only headers along that hold no key, where `X-Api-Key`
  used to go too. A line break in a header is refused over https as well, and your own `Content-Length` header no
  longer turns the body into a second request.
- **Mounts**: a server behind one that sends its headers a byte at a time, or `100 Continue` without end, no longer holds
  a thread past `query_timeout_ms`. An unasked-for 101 is a 502.

### Added

- `quackapi_serve(..., server_timing := true)` tells the browser's developer tools how long the server and its SQL took,
  in a [`Server-Timing` header](docs/guide/monitoring.md#timings-in-the-browser).
- `quackapi_serve(..., service_version := '1.4.2')` says in every trace which release it comes from.
- `CREATE MOUNT … TO 'http://a:9000', 'http://b:9000'` shares requests between
  [several servers](docs/guide/from-fastapi.md#several-servers-behind-one-mount), leaves out one that is down and tries
  the next, without sending a write twice. `WITH (health = '/health')` asks them regularly.
  `quackapi_mount_targets()` and `quackapi_metrics()` show how they are.
- WebSockets pass through `CREATE MOUNT`.
- A request that waits for the server behind a mount ends with `quackapi_cancel_request`, with `cancel_on_disconnect`
  when its client leaves, and when the time of `drain_timeout_sec` is over.
- [Sign-in for AI assistants without an identity provider](docs/guide/mcp-tools.md#signing-in-with-oauth):
  `CREATE AUTH … AS OAUTH SERVER (ISSUER 'https://orders.example', USERS people)`. Claude on the web and others open a
  page of your server, people sign in with a password or a `CREATE LOGIN`, and every tool call runs as that person.
  `quackapi_oauth_grants()` lists who allowed what, `quackapi_revoke_oauth_grant(id)` ends it.
- [Sign-in with GitHub](docs/guide/auth.md#github): `CREATE LOGIN … (PROVIDER github, …)`. Other OAuth 2.0 providers
  without OpenID Connect work with `AUTHORIZE_URL`, `TOKEN_URL`, `USER_URL` and `SUBJECT`.
- [`ALLOW ( SELECT … )`](docs/guide/auth.md#who-may-enter) in `CREATE LOGIN` says who may enter, for every provider. Its
  columns become claims. `CLAIMS 'a AS b'` renames one.
- `quackapi_serve(8000, reload := 'app.sql')` follows your SQL file. Save it, and the running server has the new API at
  once, without dropping a connection. A file with a mistake leaves the API as it was, and rows are never touched.
  `quackapi_load('app.sql')` does it once, for a deploy, and `quackapi_reloads()` says how it went. A request or
  WebSocket from before the change never gets past what the new file closes. [Guide](docs/guide/reload.md).
- [`quackapi_run`](docs/guide/run-programs.md) runs a program from a handler without a shell, so no value from a request
  can become a command. Exit code, output and errors come back as columns. `quackapi_run_lines` returns the output line by
  line while the program runs, for example as server-sent events. Off until `SET GLOBAL quackapi_run_programs = […]`
  names the programs, and stopped with the request. Linux and macOS.
- **[Self-dispatch](docs/guide/self-dispatch.md) for real work.** `quackapi_selfdispatch` takes values (`params := {id: 7}`),
  a time limit (`timeout_ms`), and `rollback := true` to try something without keeping it. A list of statements runs in
  order on one connection, with a receipt for each. Receipts say when the statement ran, for how long, and what went wrong.
- `CREATE LANE crm WITH (rate = '10/1s', at_once = 4)` limits everything that names the lane: `quackapi_selfdispatch`,
  calls to other services with `quackapi_fetch` and its relatives, programs with `quackapi_run`, and queues. A server's
  429 makes the lane wait as long as it asks, and the call is sent again. Statements in a lane overlap far beyond the
  number of threads: 16 that wait 0.6 seconds each take 0.6 seconds together, not 3.9.
- `CREATE QUEUE … WITH (run = 'sql', at_once = 10)`: a running server [runs the queued SQL](docs/guide/queue.md#queues-that-run-sql)
  itself. `quackapi_enqueue` takes `key` for jobs that must follow each other, and `run_at`. `quackapi_queue_runs()` lists
  every run with its answer or error.
- A route that reads only `$body` takes a text body of its own type whole, as `VARCHAR`: `application/sdp` (WebRTC
  offers for WHIP), XML, YAML and `text/` types such as CSV. `text/plain` stays refused, since another site's page can
  send it without asking first, and so do bytes that are not UTF-8.
- `PARAM <name> FILE` and `FILE[]`: an upload goes to a file on disk while it arrives, and the handler gets its path, so
  a body of gigabytes takes no memory. It works for the files of a form and for a whole body, and the file is deleted
  when the request ends. `quackapi_keep_file(path, folder, name)` keeps it. `max_request_bytes` of such a route may be
  higher than the server's ([guide](docs/guide/request-bodies.md#large-files-on-disk)).
- `BODY CSV`, `BODY NDJSON` and `BODY PARQUET` read many rows with `quackapi_body()`, as `BODY ARROW` does. One route can
  take several formats, and a 422 names the line and the column of a value that does not fit
  ([guide](docs/guide/request-bodies.md#csv-ndjson-and-parquet-many-rows-at-once)).
- A client that sends more than `max_request_bytes` can read the 413, where it used to see a closed connection at times.
- [An example that replays what AI agents asked](examples/agent-replay/README.md): it reads their transcripts and shows
  which past tool calls would fail or get another answer after a change of your routes.
- [An example that puts the browser's wait beside the server's time](examples/browser-timing/README.md), so that a slow
  page shows whether it is the SQL, the network, the download or the browser.
- `quackapi_fetch(method, url, body, headers)` calls another service with any method: GET, HEAD, OPTIONS, POST, PUT,
  PATCH, DELETE. The body can be text, JSON or a BLOB ([guide](docs/guide/call-other-services.md)).
- `quackapi_fetch_events` and `quackapi_fetch_lines` give another service's answer as rows while it arrives. A route
  with `FORMAT sse` or `WITH (stream := true)` can so pass on an LLM's answer, changed in SQL. When the client leaves,
  the call ends. `http://` only.
- `quackapi_openapi_macros(document, schema)` writes a macro for each operation of another service's OpenAPI document,
  so that `github.repos_get('duckdb', 'duckdb')` works in any handler or query
  ([guide](docs/guide/call-other-services.md#sql-functions-from-an-openapi-document)).
- `retries := n` in `quackapi_fetch`, `quackapi_get` and `quackapi_post` tries again after a failed connection, 429,
  502, 503 or 504, with growing pauses and `Retry-After`. `public_only := true` refuses addresses inside your network.

### Changed

- A route that is one `postgres_query` call with `params` has Postgres keep the statement's plan between requests. That
  is less work for Postgres on every request, and its values show up in `pg_stat_activity` as `EXECUTE quackapi_…(…)`.
  See [Postgres](docs/guide/postgres.md).
- Handlers that DuckDB plans anew for each request take 4 to 20% less processor time. When large and
  small requests come together, half of the small ones are answered about a third sooner.
- `quackapi_get` and `quackapi_post` over `https://` send a request once unless you ask for `retries`. DuckDB's client
  used to repeat some of them by itself, with pauses that ignored the time limit.
- A header whose value is NULL is left out of a call. It was sent empty.

### Fixed

- `public_only`, webhooks and sign-in keys failed over https with the httpfs of DuckDB 2.0. They work now, and always
  check the certificate, whatever DuckDB's own setting says.
- `quackapi_fetch` and mounts took `103 Early Hints` for the answer. The real one comes through now.
- `quackapi_serve(..., block := true)` kept a transaction open for as long as it served. After updates, DuckDB could not
  clean up, its log grew without end, and `CHECKPOINT` was refused. The query now waits after its transaction has ended.
- A start without internet access took 8 to 10 seconds, and minutes where a firewall drops packets, because quackapi
  tried to download `curl_httpfs` many times. It takes 3 seconds at most now, and next to nothing when the connection is
  refused.
- Calls to other services from many requests at once waited for each other: DuckDB's 16 `async_threads` made all of
  them. They have [threads of their own](docs/guide/call-other-services.md#how-many-calls-at-once) now, and a request
  that waits for another service no longer uses a processor core for that.
- An idle server with `block := true` used a whole processor core, as did `quackapi_wait` and
  `quackapi_stop(wait := true)` while they waited.
- `quackapi_check()` called a route with `PARAM … UPLOAD` broken, and a `BASIC` sign-in whose table has a policy. It now
  also covers the `ALLOW` of a login.
- A streamed answer (`FORMAT sse`, `stream := true`) that DuckDB was still working on ended after `query_timeout_ms` in
  total. That limits the wait for each piece, as documented, so a stream can go on for hours.
- `FORMAT sse` on a busy server, or with `threads = 1`, held events back until many had come together.
- A `WITH (stream := true)` answer may take longer than `query_timeout_ms` as a whole. The limit is for each piece, as
  documented, but a longer answer broke off.
- A `timeout_ms` of a second or less counts for `https://` too: the call had no limit at all. It is rounded up to whole
  seconds there.
- `SET threads` inside a self-dispatch or an exec route ended the process. It is refused with a message now.
- `quackapi_selfdispatch(...)::JSON`, and a table API or route that returned a whole receipt, ended the database.
- A dispatch whose last statement returned a type, such as another dispatch's receipt, answered 500 although it had run.
- Waiting for several `quackapi_get` or `quackapi_post` calls kept a processor core busy.

## 0.3.0 (2026-12-26)

### Security

- `hide_errors` also covers the database's words in 409 and 422 answers of routes, table APIs and GraphQL, which could
  hold SQL and stored values.
- `ROLLBACK` takes back what `CREATE`, `ALTER` and `DROP` of routes, policies, logins and every other definition
  changed in the transaction. A dry run that dropped a row policy used to leave the rows open. With `quackapi_save()`,
  the file is updated at `COMMIT`. One connection at a time can have such changes open.
- With a policy, `FROM 'other.db'` in a route is refused: it read a protected table out of a database file.
- `IDEMPOTENT` on a webhook's signature header recognises a repeat however the signature is written (upper and lower
  case, extra list entries), for every HMAC style.
- `quackapi_webhook_secret` and `quackapi_send_webhook` take an endpoint ID, so two customers who enter the same
  address get different secrets. Secrets without an ID stay the same.
- `quackapi_async_jobs()` lists the jobs of every tenant, so a tenant's request gets a 403 for it.
- `quackapi_verify_password` answers `false`, never `NULL`, for a missing hash or password, so that a check written as
  `NOT quackapi_verify_password(...)` refuses too.
An audit of the whole server. Each hole was tried out before it was closed, and each has a test ([#128]).
- **Row policies**: errors and column statistics no longer reveal rows that a policy hides, such as a failed cast that
  quoted another customer's value. With a database per tenant, the policies on several tenants' tables all apply, not
  only the first.
- **Masking policies**: a caller who sees a table API's key masked can no longer write by guessing it.
- **Tenants**: `query_table($name)` no longer reads files, DuckDB's lists of databases, or quackapi's own tables.
- **Streams**: the most specific one answers, as with routes. A public `/ev/:topic` used to answer for `/ev/admin`,
  which had `REQUIRE`.
- **Mounts**: another spelling of a path, such as `//private/x` or `/./private/x`, no longer gets past a mount's
  `REQUIRE`. `X_Auth_Subject` and other underscore spellings of the headers that quackapi sets are dropped.
- **Requests**: an invalid `Content-Length` is a 400 and closes the connection, so that nothing can be hidden behind it.
  Thousands of body fields whose names share a hash no longer keep a worker busy, and validation answers list at most
  100 problems.
- **Arrow bodies**: some encodings that DuckDB can't read, such as a dictionary of structs, ended the process or made it
  refuse every query until a restart. So did a batch that lied about its NULLs, and a few bytes could stand for billions
  of rows. All are a 422 now.
- **Body checks**: a field that `BODY TYPE` or `BODY SCHEMA` describes only comes from the checked body, not from a
  query value or another spelling. Numeric limits refuse `NaN`.
- **Sign-in**: users of different `CREATE LOGIN` providers with the same `sub` no longer share idempotent answers, jobs
  or rate limits. Refusing a password takes equally long whether or not the user exists, and a `RATE LIMIT` by address
  refuses `BASIC` guesses before the password is checked. A JWT signature has one accepted spelling.
- **Webhooks**: `IDEMPOTENT` on a signature in hex ignores letter case, so a repeated message stays a repeat.
- **GraphQL**: a request is limited in how much there is to check and in the size of its arguments. With introspection
  off, errors suggest no names. `quackapi_graphql_allow_all` leaves out quackapi's own tables.
- **Middleware**: `AFTER` middleware can refuse a streamed answer with an empty body.
- **Outgoing calls** keep their time and size limits across redirects and error answers.
- **Recordings and the access log** leave out secrets in more places: API keys in the query, tokens inside text, and
  redirects.
- `hide_errors` also covers the close reason of WebSockets, and `trusted_hosts` a `/health` route of your own.
- A row access or masking policy that used a parameter other than `$claims_*`, for example a misspelled `$claim_sub`,
  let the request choose its value. Such a policy is refused, and one that is already saved denies access. ([#135])
- `ALTER TABLE … ROW ACCESS POLICY` and `SET MASKING POLICY` accepted tables and columns that do not exist, which left
  the real table open. They also check that the types fit. ([#135])
- Middleware on a group with a misspelled name was accepted and never ran. ([#135])
A second audit found these, also each with a test:
- **MySQL**: a backslash in a request value could add SQL of the caller's own to a query on an attached MySQL table.
- **Postgres and MySQL**: an error no longer shows the connection string and its password. A route's `TIMEOUT` also
  stops the statement on the database server, where it used to go on.
- **Row policies** cost nothing where the query has no step that could reveal a hidden row, so `ORDER BY ... LIMIT` and
  joins on a protected table are fast again.
- **Deeply nested JSON** inside a form field, a query value, a header, a WebSocket message or an MCP argument ended the
  process. It is a 422 now, as in a JSON body.
- **Signed webhooks**: a query value no longer replaces a field of the signed body.
- **Body checks** also see fields that `BODY SCHEMA` describes inside `allOf`, `anyOf`, `oneOf`, `if` or a `$ref`.
  `extra := forbid` refuses a second copy of a field in the query.
- **Limits**: `GE`, `LE` and `PATTERN` hold for each value of a list.
- **Mounts**: `/private;v=1/x`, `/x/..;/private/x`, paths with a backslash and `/Private/x` don't get past `REQUIRE`.
- **Background jobs**: a job fails when its route got another `REQUIRE` after it was made.
- **Tenants**: `pragma_storage_info($name)` and `duckdb_table_sample($name)` read only the tenant's own tables.
- **Static folders** follow the `cors` of their group.
- **The access log** leaves out tokens in paths.
- An `ARRAY` value of the wrong length, a stored `VARIANT` whose names differ only in case, and an MCP version header that
  is not UTF-8 no longer end in a 500.
- Examples in the guide that read a file or an address straight from the request now check it first.
A third one, on the newest code:
- **Slow clients**: about a thousand connections that sent a body one byte at a time could hold every thread, and one of
  them could hold up `quackapi_stop(wait := true)` for good. After `read_timeout_sec` a body has to arrive at 500 bytes a
  second on average, and a stop ends the reading after `drain_timeout_sec`, or `read_timeout_sec` without one.
- **Row policies**: a search with `LIKE ... ESCAPE` no longer tells how a hidden value starts.
- **`/openapi.json` and the MCP tool list** are kept between requests. With 300 routes each request took seconds of work
  and nobody needs to sign in for it.
- **Deeply nested JSON** in a `BODY BLOB` or `BODY ARROW` value no longer ends the process when the handler casts it to
  `VARIANT` or calls `json_contains`. Both refuse more than 256 levels.
- **Streams**: one that is opening while its auth scheme changes ends too.

### Added

- Three larger examples, tested on every change: [an online shop](examples/shop/README.md),
  [a team chat](examples/chat/README.md) and [a FastAPI app next to its port](examples/from-fastapi/README.md).
- `CREATE MIDDLEWARE … AFTER ALL` also runs for requests that were refused before the handler, such as 401, 403, 404
  and 429, so it can keep an audit log.
- Middleware: `$path_json`, what the path captured. The names in `$headers_json` are in lower case now.
- `$query_string` in a handler is the query as the client wrote it, for example to keep it in a redirect.
- `CREATE ROUTE … GET '' GROUP g` answers at the prefix of the group.
- `PAGINATE` works with `FORMAT arrow` and `parquet`, and with those types in `Accept`.
- `set_cookie` and the values of `response_headers` can be lists: one header for each element. Two `set_cookie`
  columns add up.
- `quackapi_restore(api_keys := ['customers'])` restores only the API keys of these auth schemes, for an API whose
  routes are in a script.
- `quackapi_run_route('name', params, claims)` runs a route from SQL without a sign-in, for schedules and to start
  `ASYNC` jobs per row; a 4xx or 5xx answer is an error.
- `DELETE /jobs/<id>` cancels a background job, and `quackapi_cancel_request('job_…')` now also cancels one that
  waits.
- `$job_id`, `$job_attempt` and `quackapi_job_progress` in `ASYNC` handlers; `/jobs/<id>` shows `progress` and
  `message`.
- `quackapi_async_jobs()` lists background jobs with route, subject, status, attempts and error.
- Priorities: `quackapi_enqueue(queue, payload, max_attempts, priority)` and `ASYNC (priority = 5)`.
- The table `quackapi_webhook_attempts` logs every attempt to deliver a message.
- Secrets from the environment: `SECRET getenv('NAME')` in `CREATE AUTH`, `CREATE LOGIN` (`CLIENT_SECRET`) and `CREATE
  WEBHOOK`. A missing variable is an error that names it. `quackapi_save()` keeps the name, and a restart reads the
  variable again ([guide](docs/guide/auth.md#keep-the-secret-out-of-your-sql)).
- One database per tenant also for API keys: `CREATE AUTH … AS API_KEY (TENANT_CLAIM 'sub')`.
- MCP tools have the descriptions and examples of their arguments.
- New guides: [operating a running server](docs/guide/operating.md) and [HTML pages](docs/guide/html-pages.md). New
  recipes: a `PATCH` that tells an absent field from `null`, a stored file under its own name.
- A running server keeps a SQLite file open between the requests of a route that is one `sqlite_query` call, so the
  file's schema is not read again for every request. See [SQLite, MySQL and Parquet](docs/guide/sqlite-mysql-parquet.md).
- `CREATE QUEUE … WITH (keep = '168h')` deletes `done` and `dead` jobs after that time.
- A route that is one `postgres_query`, `mysql_query` or `sqlite_query` call skips DuckDB's planner also when its select
  list takes columns by pattern, as in `SELECT COLUMNS('^n')::BIGINT, COLUMNS('^t') FROM sqlite_query(...)`.
- [GraphQL](docs/guide/graphql.md) reads related rows, filters, sorts, pages, counts and groups, and writes to tables that
  are `WRITABLE`. Each query is one SQL statement. Row and masking policies apply at every level, and queries are limited
  in depth and rows. GraphiQL and other tools work, because the schema can be asked for.
  `CREATE GRAPHQL FOR ROUTE` makes a route a field.
- [`CACHE`](docs/guide/cache.md) keeps a route's answer until its data changes, or for a time with `CACHE TTL '30s'`.
  Answers have an `ETag`, and a client whose copy is current gets a 304 ([#112]).
- [`PAGINATE BY id`](docs/guide/pagination.md) answers a list one page at a time, with a `Link` to the next ([#112]).
- [`CREATE STATIC`](docs/guide/static-files.md) serves a folder under any path, with sign-in, ranges, downloads and
  single-page apps ([#112]).
- [`CREATE HOOK … ON START` and `ON STOP`](docs/guide/hooks.md) run SQL with the server, and `drain_timeout_sec` limits
  how long a stop waits for requests ([#112]).
- `WITH (stream := true)` also sends JSON lists of any size, and streamed answers are compressed ([#112]).
- `error_format := 'problem'` answers errors as [RFC 9457 problem details](docs/guide/headers-cookies-redirects.md#errors-as-problemjson) ([#112]).
- **Monitoring** ([guide](docs/guide/monitoring.md), [#107]):
  - `quackapi_requests()` splits each request's time into nine stages, and `after :=` returns only newer requests.
  - `quackapi_routes()` says how each handler runs and what keeps it from a faster path.
  - `quackapi_metrics_text()` for a Prometheus `/metrics` route, and `quackapi_metrics()` as rows.
  - `otlp_endpoint` on `quackapi_serve` sends OpenTelemetry traces, and joins the caller's trace. `quackapi_spans()`
    shows them without a collector.
- An event stream with an interval binds `$last_id` to the last event it sent, so it can send each row once
  ([#107]).
- [`CREATE API FOR TABLE … WRITABLE`](docs/guide/table-api.md) also makes create, replace, update and delete routes.
  Every list route made from a table filters by any column, sorts, and pages by key. The statement takes `REQUIRE`
  and `GROUP`, and `DROP API FOR TABLE` removes its routes ([#98]).
- `MCP TOOL '<description>'` on a route offers it to AI assistants at `POST /mcp`, behind the same sign-in, row policies
  and checks as any other request ([#95]). See [routes as tools](docs/guide/mcp-tools.md).
  When tools require an identity provider's token, assistants find the provider and sign their user in with OAuth.
- `quackapi_get` calls another service with GET, with the same options and answer columns as `quackapi_post` ([#70]).
- `BODY BLOB` gives a route the exact bytes of the request ([#60]).
- [`quack_to_fastapi`](bridges/to_fastapi/README.md), SQL files that write a route out as FastAPI, Pydantic and
  TypeScript code ([#64]).
- Logging of the SQL that DuckDB runs, with times and errors, and `quackapi_stop(wait := true)` ([#62]). See
  [SQL execution logging](QUERY_LOGGING.md).
- `quackapi_active_requests()` lists the requests a server is working on and `quackapi_cancel_request` stops one.
  `quackapi_route_stats()` has speed and errors per route for the last minute, and `quackapi_servers()` now says how
  busy each server is ([#92]). See [the reference](docs/reference/functions.md#quackapi_active_requests).
- [An admin page](docs/guide/admin-page.md) at `/quackapi/admin` shows the same in a browser, with a button to cancel a
  request. It exists only when `admin_auth` and `admin_claim` on `quackapi_serve` say who may see it ([#92]).
- A handler decides its own answer: `quackapi_error(404, 'No such book')` ends the request with that status and
  message, and columns named `response_status` and `response_headers` set the rest. See
  [Errors](docs/guide/headers-cookies-redirects.md#errors-from-a-handler) ([#99]).
- `PARAM` takes any DuckDB type, such as `DATE`, `DECIMAL(10, 2)`, an `ENUM` or `VARCHAR[]` for a repeated query
  value, and `PATTERN`. `/files/{name:path}` takes the rest of a path ([#99]).
- `SUMMARY`, `DESCRIPTION`, `TAGS` and `DEPRECATED` on a route, and `api_title`, `api_version`, `api_description` and
  `docs` on `quackapi_serve`. The API description shows body fields as a body, with limits and allowed values
  ([#99]).
- `quackapi_hash_password` and `quackapi_verify_password` ([#99]).
- `WITH (stream := true)` sends CSV and NDJSON of any size while the query runs ([#99]), and Arrow ([#109]).
- `BODY ARROW` takes many rows in one request from pyarrow, pandas, Polars or JavaScript, and `quackapi_body()` reads
  them. See [Arrow request bodies](docs/guide/request-bodies.md#arrow-many-rows-at-once) ([#109]).
- `max_streams` (1,000) limits open event streams, WebSockets and streamed answers ([#99]).
- [Several statements in one route](docs/guide/routes-and-params.md#several-statements-in-one-route), written between
  `$$` and `$$`: all of them happen or none does ([#99]).
- [`CREATE MOUNT`](docs/guide/from-fastapi.md) sends requests that no route here answers to another server, so a
  FastAPI app can move over one route at a time ([#99]).
- `RETURNS (id INTEGER, …)` on a route [declares its answer](docs/guide/response-formats.md#promise-the-columns-of-an-answer).
  A column added to the table later is never sent by accident ([#99]).
- Sign-in with [a name and password](docs/guide/auth.md#user-name-and-password-http-basic) from your own table, with an
  API key in the address or a cookie, and optionally, with `REQUIRE … OPTIONAL`. `TOKEN_URL` makes the Authorize
  button of `/docs` ask for a name and password ([#99]).
- [`FORMAT sse`](docs/guide/stream.md#events-from-a-route) sends events from any route, also from a `POST`. Columns
  such as `sse_event` name them ([#99]).
- [`CREATE ERROR HANDLER`](docs/guide/headers-cookies-redirects.md#your-own-error-pages) for your own error pages
  ([#99]).
- CORS per route, group and stream, and on `quackapi_serve` the rest of the CORS settings, `trusted_hosts`,
  `https_redirect`, `security_headers` and `hide_errors`. See
  [which sites and hosts may use it](docs/guide/running-a-server.md#which-sites-and-hosts-may-use-it) ([#99]).
- `PARAM x UPLOAD` and `UPLOAD[]` give [uploaded files](docs/guide/request-bodies.md#several-files-their-names-and-types)
  with name, type and size. A repeated header fills a list ([#99]).
- `WITH (extra := 'forbid')`, and `MULTIPLE_OF`, `MIN_ITEMS`, `MAX_ITEMS`, `DESCRIPTION`, `EXAMPLE`, `DEPRECATED` and
  `HIDDEN` on a `PARAM` ([#99]).
- `HIDDEN` and `OPENAPI '<json>'` on a route, and options to move, change or host `/docs` and `/redoc`. See
  [the guide](docs/guide/openapi.md#move-or-change-the-pages) ([#99]).
- A [Docker image](docs/guide/docker.md) that you build yourself, and that runs one SQL file as a server ([#93]).
- `quackapi_max_nesting_depth` (32 by default) stops a route or statement that calls itself. It used to crash the
  process ([#76]).
- Tokens from Auth0, Okta, Google, Amazon Cognito and similar: `CREATE AUTH … AS JWT` takes a `JWKS` address, RS256 or
  ES256, and checks the issuer and audience ([#96]). See [sign-in](docs/guide/auth.md).
- `CREATE LOGIN` signs browsers in through those providers and starts a session in a cookie ([#96]).
- `quackapi_sign_token` signs a token with a scheme's secret, and `COOKIE` reads one from a cookie ([#96]).
- `TENANT_CLAIM` on `CREATE AUTH … AS JWT` runs each request in its tenant's own database, named by a claim in the
  token, and refuses the other tenants' ([#110]). See
  [one database per tenant](docs/guide/auth.md#one-database-per-tenant).
- `REQUIRE`, groups and middleware on event streams and WebSockets ([#96]).
- `trusted_proxies := '127.0.0.1'` on `quackapi_serve` gives rate limits and logs each visitor's address when a proxy is
  in front. The new [HTTPS guide](docs/guide/https.md) has tested Caddy and nginx setups ([#97]).
- `quackapi_save()` keeps routes, auth schemes, groups, streams and the rest in the database file, and
  `quackapi_serve(8000, restore := true)` brings them back ([#94]). JWT secrets are left out unless you ask for them.
  See [Keep your API after a restart](docs/guide/after-a-restart.md).
- API keys that quackapi makes, limits and counts: `quackapi_create_api_key`, `quackapi_rotate_api_key` and
  `quackapi_revoke_api_key`, with expiry, scopes, and quotas per day or month. `quackapi_api_keys()` and
  `quackapi_api_key_usage()` list the keys and what they use ([#111]). See [API keys](docs/guide/api-keys.md).
- `SCOPE 'orders:read'` after `REQUIRE`, on routes, groups, streams, GraphQL mounts and table APIs, for API keys and for
  tokens from an identity provider ([#111]).
- `quackapi_check()` names the routes that a schema change breaks, before you commit it, and
  `quackapi_route_dependencies()` lists the tables and columns that each route reads and writes ([#105]).
- `quackapi_record()` keeps real requests and answers, without passwords and tokens, and `quackapi_replay()` sends them
  to changed routes and lists the answers that differ ([#105]). See
  [Catch breaking changes](docs/guide/catch-breaking-changes.md).
- `duckdb_functions()` describes every function of quackapi, with parameter names, an example and a category, so tools
  and assistants that are connected to the database can find out how to call them ([#122]).
- `ASYNC` on a route answers 202 with a job id at once and runs the handler in the background. Status and result are at
  `/jobs/<id>`, for the caller that asked. See [background jobs](docs/guide/background-jobs.md).
- `IDEMPOTENT` on a route: a request repeated with the same `Idempotency-Key` gets the first answer and does not run
  twice. See [repeating a request safely](docs/guide/idempotency.md).
- `CREATE AUTH … AS HMAC` checks signed webhooks from Stripe, GitHub, Slack and Standard Webhooks senders.
  `CREATE WEBHOOK` and `quackapi_send_webhook` send signed ones, try again when the receiver fails, and refuse
  internal addresses. See [webhooks](docs/guide/webhooks.md).
The following came from comparing requests with FastAPI one by one, trying every statement with odd but valid syntax,
and testing the code that no test reached ([#135]).
- A `PARAM` that the handler does not use is now checked, described in `/openapi.json` and accepted by `extra :=
  'forbid'`, as FastAPI does. Before, it was ignored without a word.
- The API description lists the errors that clients of a route meet: 401 for `REQUIRE`, 403 for `SCOPE`, 429 for `RATE
  LIMIT` and API key quotas, 409 for writes, 400, 413 and 415 where they apply, with their headers
  (`WWW-Authenticate`, `Retry-After`, and `Link` and `Location` on the answers that have them). Statuses that the
  handler's SQL spells out, in `quackapi_error(404, '...')` or `response_status`, are listed too.
- User-defined `ENUM` and `STRUCT` types are described once, in `components.schemas` under their own names, so
  generated clients have classes such as `Genre`. Errors are there as `HTTPValidationError`, `HTTPError` and
  `Problem`.
- GraphQL route fields take and answer lists such as `[String!]`, and user-defined enums under their names.
- Every name in a statement can be quoted, so `CREATE ROUTE "my route"` and `CREATE QUEUE "a-b"` work.
- `E'…'` and `$$…$$` work wherever a statement takes a text.
- The clauses of `CREATE ROUTE` can be in any order: `STATUS`, `SUMMARY` and the others may also follow `BODY` and
  `PARAM`.
- Policies can be bound to columns whose names need quotes, and their columns can have any type, such as
  `DECIMAL(10,2)`.
- `PARAM` types of more than one word work: `TIMESTAMP WITH TIME ZONE`, `DOUBLE PRECISION`, `CHARACTER VARYING`; also
  in `RETURNS`.
- `DELETE` routes read a JSON or form body, as `POST`, `PUT` and `PATCH` do.
- A `BOOLEAN` parameter takes `on` and `off`, so a ticked checkbox in an HTML form works.
- A `TIMETZ` parameter takes a time that ends in `Z`.
- `RETURNS (id INTEGER NOT NULL, …)` promises that a column is never null: the API description says so, and a NULL
  there is a 500.
- MCP: clients that speak revision 2025-03-26 can send up to 100 messages in one request, as that revision allows.
- `quackapi_check()` and `quackapi_route_dependencies()` include the tables of `/graphql` (`CREATE GRAPHQL FOR
  TABLE`), each under its own name.

### Changed

- The 409 that remains after a write conflict has `Retry-After: 1` and says "Another request was writing the same data
  at the same time. Send this request again". An error handler that matched DuckDB's own text needs a change.
- `quackapi_error` in a stream answers with its own status before the first event. A WebSocket upgrade is refused with
  that status; later it closes with 4000 plus the status, such as 4404.
- `CREATE MOUNT … REQUIRE` no longer sends the key, token or password it checked on to the other server. `WITH
  (forward_credential = true)` does. `WITH (header = '<name>: <value>')` sends a header of your own.
- A server start prints one line. `log_level := 'debug'` lists every setting. `http_client := 'httplib'` no longer
  prints DuckDB's deprecation warning.
- `error` at `/jobs/<id>` is an object such as `{"detail": "try later"}`, no longer JSON inside text.
- A server hands memory back to the system two seconds after requests or answers of a megabyte or more stop coming.
  It used to keep it for as long as it ran: 1.1 GB after 32 clients had each fetched a 12 MB answer, now 90 MB.
  While they keep coming, it does so once a minute, so that a busy moment is not held on to.
  See [Performance](docs/guide/performance.md#memory-after-large-requests).
- Times in `quackapi_jobs` are UTC. They were in the session's time zone, so jobs were late or early after that changed.
  If you insert jobs yourself, write `make_timestamp(epoch_us(now()))` instead of `now()::TIMESTAMP`. If your sessions
  were not in UTC, make the jobs that wait from before due once:
  `UPDATE quackapi_jobs SET visible_at = make_timestamp(epoch_us(now())) WHERE status IN ('pending', 'running')`.
- An open event stream or WebSocket ends when its stream or its auth scheme is replaced or dropped, or a policy on its
  tables changes. The client reconnects and gets what holds now. It used to go on under the old rules.
- An event stream that is silent for 15 seconds sends an empty comment, so that proxies keep the connection.
- **`PATTERN` tells upper and lower case apart**, as RE2 and Pydantic do. `PATTERN '^[a-z]+$'` used to
  accept `ABC`; write `(?i)` in front to keep that ([#128]).
- `{name:path}` does not match a path with a `.` segment, and `$path` in middleware has single slashes ([#128]).
- In a tenant's route, `query_table('file.csv')` is refused. `FROM 'file.csv'` works ([#128]).
- An `ASYNC` route answers 503 with `Retry-After` when 10,000 jobs wait in its queue. `max_queued_jobs` changes it.
- `RATE LIMIT BY ip` counts an IPv6 /64 network as one client.
- Error answers no longer quote the handler's SQL. The server's log still does.
- A `BODY SCHEMA` or `BODY TYPE` route refuses a body that names a field twice.
- A route name can't start with `__quackapi_`, and a group can't take a `policy` option, which never had an effect.
- **`TIMEOUT` on a route also limits its SQL**, whether that is shorter or longer than the server's `query_timeout_ms`.
  A route with `TIMEOUT '3m'` was still stopped after the server's 30 seconds ([#122]).
- **A table or column that a policy protects can't be renamed** until the policy is taken off. The rename used to work,
  and to leave the table without its policy ([#122]).
- A `GET` route of your own at `/health` or `/healthz` takes the place of the built-in one. Before, the server did not
  start ([#122]).
- **A write that breaks a table's own rules no longer answers 500.** A duplicate or a missing referenced row is a 409;
  a broken `NOT NULL` or `CHECK` is a 422 ([#99]).
- **A JSON body needs `Content-Type: application/json`**, otherwise the answer is a 422. Before, a body without any type
  was read as JSON, which let a page on another site post one. `strict_content_type := false` brings that back ([#99]).
- **The most specific route wins**, not the one created first: `/users/me` before `/users/:id` ([#99]).
- Open streams and slow requests no longer use up the workers. Before, half of `worker_threads` (16) was the most
  streams that could be open, and 32 slow queries stopped every other request. `worker_threads` that you set yourself
  stays exact ([#99]).
- Mistakes inside a nested JSON body are all reported, each at its own place, such as `["body","items",2,"qty"]`
  ([#99]).
- **List routes made by `CREATE API FOR TABLE` answer 422 to a query parameter they do not know.** They used to
  ignore it ([#98]).
- A GraphQL query with an unknown field, argument or type is refused as a whole, as the specification says, and errors
  have a place and a code. `POST` needs `Content-Type: application/json`.
- **`$claims_…` in a stream comes only from the checked credential.** It used to be filled from the query string
  ([#96]).
- **Starting a second server on a port in use is now an error.** Before, both started and shared the requests. To
  run several processes on one port, pass `reuse_port := true` to each ([#78]).
- **Writes that collide on one row are tried again** when that is safe, and answer 409 when it is not. They used to
  answer 500 ([#78]).
- **`JSON`, `MAP`, `ARRAY`, `UNION`, `UHUGEINT` and `BIGNUM` columns are sent as JSON values**, not as strings. Remove
  a second decode of a `JSON` column from clients, or select `payload::VARCHAR` to keep the string ([#108]).
- **Timestamps are sent as RFC 3339**, `"2026-02-28T21:59:59.500000Z"`, and times with six digits, as FastAPI does
  ([#108]). See [How values are written as JSON](docs/guide/routes-and-params.md#how-values-are-written-as-json).
- A body that doesn't fit its `BODY TYPE` is rejected with the place that is wrong, such as
  `["body","moves",0,"stock_id"]`, instead of `["body"]` ([#108]).
- Checking an API key takes the same time with one key as with ten thousand. It used to copy every key ([#111]).
- Less work per request: handlers are planned once instead of twice, handlers that read no table skip planning, and
  rows and JSON bodies are converted without extra queries ([#74], [#77], [#81]). Lookups by an indexed column and
  routes that are one `postgres_query` call skip most of DuckDB's planning ([#87]).
- Requests that write to the same SQLite file through `sqlite_query` routes wait for each other inside the server and
  go on the moment the one before has committed. They used to sleep and look again, as SQLite makes connections do,
  which left the file unused most of the time: with eight workers and 32 clients, inserts, updates and deletes are
  about twice as fast, and the slowest 1% take 12 to 19 ms instead of 65 to 68.
- An upload route that reads fields of its file, as in `$file.filename` and `$file.content`, no longer copies the whole
  file for each field it reads. A 1 MB upload is about 35% faster.
- A route that is one `postgres_query` or `mysql_query` call keeps its connection for the next request also when its
  statement calls `encode`, `decode`, `sha256` and the other functions that only turn text or bytes into text or bytes.
  Such a route reset its connection after every request before.
- Routes that are one `mysql_query` or `sqlite_query` call skip most of DuckDB's planning too, and may name, cast and
  rename columns instead of `SELECT *` ([#101]).
- JSON bodies of 100 KB and more, and uploads, are read once and bound without another copy ([#101]).
- On Linux and macOS, an open connection that sends nothing no longer holds one of the `worker_threads`. A connection
  can now carry 10,000 requests before it is closed, up from 128 ([#87]).
- 10,000 connections can be open at once instead of 256, as far as the system lets the process open files ([#104],
  [#99]). See
  [limits](docs/RESOURCE_LIMITS.md).
- `quackapi_serve` sizes the Postgres connection pool to the number of workers and turns off its health check, unless
  you changed those settings ([#87]). See [Postgres](docs/guide/postgres.md).
The following came from comparing requests with FastAPI one by one, trying every statement with odd but valid syntax,
and testing the code that no test reached ([#135]).
- A value of the wrong type is a 422 with the error `type` and `msg` of Pydantic 2, such as `int_parsing`,
  `string_type`, `date_from_datetime_parsing`, `uuid_parsing`, `enum` or `list_type`, instead of `type_error` for all
  of them. Messages no longer show SQL type names. Clients that look for `type_error` must be changed.
- A number outside the range of its integer type is `less_than_equal` or `greater_than_equal` and names the limit.
- `PARAM body` is the field `body` of a JSON body. It was the whole body as text. `$body` without such a `PARAM` is
  still the whole body, now also when the body has a field called `body`. `BODY TYPE` together with `PARAM body` is
  refused.
- A failed `CHECK` has the type `value_error` from every route; it was `constraint` from a route of your own. A broken
  `NOT NULL` in a table API names its column and has the type `not_null`.
- A handler that fails to convert a value of its own answers 500. It was a 422 that blamed a parameter of the client.
- A whole number written as `5.0` in a JSON body is accepted for an integer `PARAM`, as in FastAPI.
- The API description lists a body as JSON only, no longer as a form too. Routes still read forms.
  openapi-python-client made clients that could not be imported.
- A route without parameters, a body or a write no longer lists a 422.
- `CREATE OR REPLACE GROUP` changes the routes, streams and static folders in the group: prefix, `REQUIRE`, `SCOPE`,
  `CORS` and tags. It used to change the group alone, so a `REQUIRE` added later protected nothing. It names the
  routes that an earlier build saved, which have to be created again first. `DROP GROUP` says which definitions keep
  their path and sign-in.
- Names of routes, groups, queues and all other definitions are case-insensitive, as they already were for `AUTH`.
- A clause, option or parameter given twice is an error. The last one used to win.
- `CREATE OR REPLACE API FOR TABLE` refuses to replace a route of yours that has a name it needs. It used to delete
  the route.
- `quackapi_serve` refuses an unknown `log_level`, a bad `threads` and negative worker, keep-alive and timeout
  settings. It used to ignore them.
- These are refused when the statement runs: `EMPTY STATUS … BODY` that is not JSON, unknown types in `BODY TYPE` and
  `BODY ARROW`, `BODY TYPE` and `BODY SCHEMA` on `GET`, a `SCHEDULE` that no cron could read, header names that no
  client can send, and a `CREATE MOUNT` port above 65535.
- `CREATE MIDDLEWARE` checks its SQL: the group must exist, a `BEFORE` middleware has to answer `allow`, and an
  unknown parameter is an error.
- Messages name the mistake: a misspelled clause, an unknown option, `IF NOT EXISTS`, a name with a dash, a table in
  another schema.
- `PARAM x JSON` binds the JSON value itself: `$x` is `JSON`, `"12"` stays a string, and text in a query that is not
  JSON is a 422. Before, it was plain text.
- A value that a type cannot hold exactly is a 422 instead of being changed: `1.255` for a `DECIMAL(10,2)`, and a time
  other than midnight for a `DATE`.
- A `TIMESTAMP` sent with an offset is converted to UTC. Before, the offset was dropped, which gave a different
  moment.
- Table APIs and GraphQL follow the same rules for `DECIMAL`, `DATE` and `TIMESTAMP` values, also inside structs and
  lists.
- A `DEFAULT` is checked against the parameter's type by `CREATE ROUTE`, and is no longer checked against its own
  rules on each request: `DEFAULT '' MIN_LENGTH 3` is an optional search text.
- `CREATE ROUTE`, `CREATE STREAM` and `CREATE GROUP` refuse paths that could never work: `/items/{id}.json`,
  `{id:int}`, a name used twice, `?` and `#`.
- `GE`, `GT`, `LE`, `LT` and `MULTIPLE_OF` are refused on types without numbers, such as `DATE`. Before, every request
  failed.
- `PARAM tag VARCHAR[]` takes a single value that starts with `[` as text: `?tag=[draft]` is one tag. `?ids=[1,2]`
  still spells a list of numbers.
- An error about a parameter with a name of its own (`QUERY 'from'`) uses that name, not the one in the SQL.
- The API description says that any column of an answer can be null (`"type": ["integer", "null"]`), unless `RETURNS`
  declares it `NOT NULL`.
- CSV answers write an empty string as `""`, so that it can be told from NULL, as DuckDB's `COPY` does.
- `STATUS` and `EMPTY STATUS` take 200 to 599. A 1xx status made clients wait for an answer that never came.
- `CREATE ROUTE` refuses a `BODY TYPE` that names a type which does not exist.
- When `Accept` lists several formats with the same weight, the first one wins; before, CSV or NDJSON beat JSON.
- Answers whose format `Accept` can change say `Vary: Accept`, and all reasons to vary are in one header.
- `RETURNS` holds the types of the columns on every request, not only their names: a route whose column changed its
  type answers 500 and is `broken` in `quackapi_check()`. A route saved by an earlier version is held to its types
  once it is created again.
- Table API: `after` answers 422 on a table whose key is neither a primary key nor unique, because it skipped rows
  there.
- Table API: text sent for a `JSON` column stays text. `"123"` was stored as a number, `"null"` as JSON null. A `MAP`
  or `ARRAY` column takes JSON, no longer its text form.
- `quackapi_post` sends the `Content-Type` given in `headers` when there is no `content_type` argument. It was
  dropped, and `application/json` was sent.

### Fixed

- A query parameter name that is not UTF-8, such as a raw byte in `?tags_<0xBD>_isnull=false`, made a table
  API's 422 answer carry that byte, so that it was not JSON. The byte is a question mark in the answer now, and
  the bytes after it stay: a name that ended in the start of a longer character took the closing quote along.
- Building on macOS and Windows.
- `quackapi_request` and `quackapi_run_route` inside one another ended the process on macOS after about 6 levels, long
  before `quackapi_max_nesting_depth` (32), because threads have a smaller stack there.
- Leaving the DuckDB shell, or opening another file in it, while a background job ran SQL of its own could crash it.
  The shell now ends its servers first: handlers are interrupted, and their jobs go back to the queue at once.
- A stop, a cancelled job or a timeout ends `quackapi_job_progress`, `quackapi_hash_password`, the queue functions,
  `quackapi_send_webhook` and `quackapi_run_route` after the current row, not after up to 2,048 rows.
- Requests that meet a write conflict are now also run again when a `LET` unnests or adds a typed parameter, when the
  handler reads `FROM unnest(…)`, `json_each` or `json_tree`, and when it calls `quackapi_sign_token`,
  `quackapi_verify_auth` or `quackapi_hash_password`. So are those whose handler looks for a free key, such as
  `max(id) + 1`, and lose it to another request, which was a 409.
- Routes with `IDEMPOTENT` run again after a write conflict, like other routes.
- `UPDATE … RETURNING` of a row that another table refers to: the 409 says to leave out `RETURNING` and `SELECT` the
  row.
- The guides say how to write updates and checks that hold when requests write at the same time. The stock example no longer loses
  updates next to a table API.
- Handlers that run again after a write conflict take turns, so fewer requests run out of time when many change one
  row.
- A WebSocket stream moves `$last_id` on after each row, as an event stream does, and no longer asks for it with a
  422.
- A browser that reconnects to a stream with `?last_id=` in its address goes on after the last event it got:
  `Last-Event-ID` wins.
- `FORMAT sse` sends each row as soon as DuckDB has it, instead of when many are ready.
- `CREATE ERROR HANDLER` also answers for what middleware refuses, unless the middleware gives a `body` of its own.
- `PAGINATE` and `CACHE` with a `$$` handler say what they need instead of reporting a syntax error.
- How to check something before anything else in a handler, and why a check joined to the data can be skipped.
- A middleware that writes, such as an audit `INSERT`, no longer needs `RETURNING`, and the log says why a middleware
  failed.
- `Range` works for `FORMAT binary` routes, with `If-Range`, and no longer changes any other answer. A handler that
  answers 206 itself is sent as it is, and `Range` on a POST or one that makes no sense is ignored.
- A 416 says how long the file is.
- Uploaded files keep names with `;`, `=` or an escaped quote. A form without fields is accepted. A text value among
  the files of an `UPLOAD[]` is a 422 instead of being dropped.
- 400, 413, 414 and 416 have a JSON body like every other error, name the size limit for 413, are logged, and reach
  `CREATE ERROR HANDLER`.
- A compressed answer has a weak `ETag`.
- `CREATE MOUNT` no longer adds a slash to its own path, and rewrites a `Location` with a query like any other.
- With a row or masking policy, routes may use `read_parquet`, `read_csv` and `read_json` with file names written in
  the route, `postgres_query` and `mysql_query`, quackapi's own lists such as `quackapi_api_keys()`, and recursive
  queries.
- The statement that binds a policy names the routes that it stops, and a signed-in client no longer reads that it is
  unauthenticated.
- A request that names another tenant's database gets 403 instead of 500, whether or not the database exists.
- `CREATE API FOR TABLE` on a table of an attached database, or on a table that already has an API, says what to do
  instead.
- `quackapi_check()` names the column of a table API's parameter instead of `value_3`.
- `quackapi_save()` makes the table for the use of API keys at once, so that cached answers are not dropped when the
  first key is used.
- `LET x AS SELECT quackapi_selfdispatch(…)` failed with "A table cannot be created with a 'TYPE' column".
- Finishing a job in the same transaction as its work; `unnest(quackapi_selfdispatch(…))` runs the SQL once per field.
- Examples in the guide to other extensions that did not run.
- `CREATE ROUTE` refuses a `BODY SCHEMA` whose `$ref` leads back to itself for the same value. Every request to such a
  route held a worker until its time was up.
- `CREATE ROUTE` refuses a `BODY TYPE` that is not JSON or has a type that does not exist or can't be read from JSON.
  It used to accept it, and every request failed.
- `$n::UHUGEINT` and `$n::BIGNUM` refuse `1.5`, as the other whole number types do. They used to round it.
- GraphQL describes `UHUGEINT` and `BIGNUM` columns as `BigInt`, `TIME_NS` as `Time` and `TIMESTAMPTZ_NS` as `Timestamp`.
  They were `String`.
- `TUPLE` columns are sent as JSON arrays, `[4,"x"]`, and can be written that way. They were text, `"(4, x)"`.
- CSV answers write `ARRAY` and `TUPLE` columns as JSON, as they do lists and structs.
- The table API takes a `BIGNUM` as a JSON number. Only a string worked.
- OpenAPI describes a table API's `JSON`, `MAP` and `UNION` columns as they are sent, not as strings, and says what the
  values of a `MAP` are.
- The table API and GraphQL can filter and sort by `BIGNUM`, `TIME_NS` and `TIMESTAMPTZ_NS` columns.
- A NULL port or start option, such as `quackapi_serve(health_routes := NULL)`, is refused. It used to end the whole
  DuckDB session with an internal error.
- **Long runs under load.** These were found by reading the code for it and by keeping servers busy:
  - Clients that upload slowly used up the threads that answer everyone else.
  - Cancelling a request that was still connecting to a dead address held up all other requests until it gave up.
  - Requests that waited for a `CACHE` answer which could not be kept ran one after the other.
  - Clients that lost their network kept their stream or WebSocket open for good.
  - `quackapi_cancel_request` and a stopping server did not interrupt the running query of a stream.
  - `quackapi_telemetry_flush` did not return while requests kept coming.
  - When DuckDB gives up on its database file, as it can after a full disk, it refuses every query until the file is
    opened again. A `block := true` server now ends then, so that whatever started it can start it again, and `/health`
    answers 503. It used to answer 500 to everything, with `/health` still fine.
  - After a `block := true` server had ended, the process ignored SIGTERM and Ctrl-C.
  - A `DELETE` whose statement also called `quackapi_enqueue` or `quackapi_selfdispatch` could wait for good, and every
    later write with it.
  - A login provider that takes connections and says nothing cost each request five seconds, one after the other. Only
    one request asks it now, and the others are refused at once until it answers.
  - A request that starts a `block := true` server in place of its own no longer waits for itself.
  - A server kept about 13 KB for every route it ever answered, also after the route was dropped. Its counters now go
    after a minute. That matters to an app that keeps creating routes under new names.
- **Saved definitions**:
  - One route that needs a type that is gone kept every other route from coming back after a restart. Now only that
    route answers 500, and the reason is printed at the start.
  - `CREATE OR REPLACE ROW ACCESS POLICY` refuses another number of columns while the policy is on a table. After that,
    the saved definitions could not be restored.
  - A change that could not be saved, for example because the disk was full, is saved later. API keys that were rotated
    in one call are saved even if a later row of it fails.
- **A Postgres or MySQL server that goes away and comes back**:
  - After a restart, a route over an attached Postgres table could answer 500 once for each connection that had waited.
    `GET` routes now take another connection, however they are written.
  - A database that hangs took all threads, and with them the routes that don't need it. Once all threads hang, further
    requests of a route that hangs get a 503 with `Retry-After`. This needs `worker_threads` to be left alone.
  - A connection whose host was gone could hold up a request for another database.
  - Connections are replaced after ten minutes, so the server follows a host name that moves to another machine.
- **Attached Postgres and MySQL tables whose columns change**: DuckDB remembers an attached table's columns for good, so
  a renamed column broke its routes until a restart, a new one stayed missing, and one whose type changed could be read
  as wrong numbers. A server now looks again every 30 seconds, and at once when a column is gone.
- A `mysql_query` route used the session time zone in `mysql_session_time_zone` for its first request only.
- **`RATE LIMIT`**: after 100,000 clients within one window, every new client was refused, on all routes with a limit.
  Now each route remembers its own 100,000, and the client whose window ends first makes room. IPv6 clients count by
  their /64 network, so one of them can't get a new quota by changing its address.
- When the system had no threads to spare: a server that could not start answering held its port without a word, a stop
  could crash the process, and one worker could go on answering 504 for good.
- **Background jobs**:
  - Old jobs, answers and idempotency keys are deleted in small steps, also with `job_workers := 0` and after the route
    that made them is gone.
  - Stopping a server no longer uses up an attempt of the jobs it interrupts.
  - A job whose answer can't be stored for a moment, because of a write conflict or a full disk, waits for that
    and is not run again.
  - Jobs wait while the database of their tenant is detached. They used to fail.
  - Setting the machine's clock ahead made running jobs run a second time. Setting it back made waiting jobs wait until
    the clock was where it had been.
- A request with an idempotency key whose commit another DuckDB database refused can be repeated with that key.
- A route over an attached Postgres or MySQL table no longer opens a new connection for every request once a route
  that is one `postgres_query` or `mysql_query` call has run. The pool keeps two connections per worker, and at most
  half of them wait for those routes. MySQL pools are sized with the server now, as Postgres pools were.
- The API docs left out a route whose path differs from another's only in upper and lower case.
- `quackapi_save()` stored webhooks, GraphQL tables and GraphQL relations under each other's names, so
  `quackapi_saved()` listed them wrongly. If you saved any of the three with a build from before this change, create them
  again and run `quackapi_save(replace := true)` ([#122]).
- `quackapi_check()` called the write routes of `CREATE API FOR TABLE` broken when the table had a policy or had lost a
  column ([#122]).
- A masked column keeps its place in `SELECT *`. It used to move to the end ([#122]).
- `CACHE TTL` counts from when an answer is ready. An answer that took longer to make than its TTL was never
  used ([#122]).
- Times at `/jobs/<id>` end in `Z`, so that JavaScript reads them as UTC ([#122]).
- An Arrow answer with an `ENUM` column works; it answered 500. Rows go out in batches of about 1 MiB instead of 2,048
  rows, which clients read faster ([#109]).
- **Row policies could be bypassed** by naming a table as `database.table`, and in five similar ways. All six are
  closed ([#100]).
- One row policy no longer blocks every route that writes. Routes that touch no protected table now run; writes to a
  protected table, and anything that can't be checked, still answer 403. See [Policies](docs/guide/policies.md)
  ([#100]).
- Stopping a `quackapi_serve(…, block := true)` process while requests ran could crash it. It now answers them first,
  so stopping can take as long as the slowest one ([#88]).
- Hostile requests found by a fuzzer: deeply nested JSON could end the process, `GET //host/path/` could redirect to
  another site, and JSON, or a value for an event stream or WebSocket, that is not UTF-8 was a 500. It is now a 422, and bodies nest at most 256 levels ([#90]).
- A request that waited for a free worker longer than `keep_alive_timeout_sec` was dropped without an answer ([#104]).
- "Try it out" in `/docs` did not work on a page loaded over HTTPS or from another machine: `/openapi.json` named the
  server's own address ([#97]).
- Requests that write an attached SQLite file at the same time are tried again, and answer 409 if the file stays
  locked. They used to answer 500 ([#108]).
- `/openapi.json` was invalid JSON when a parameter had certain defaults, such as a date ([#78]).
- The process could crash on exit after an HTTPS call ([#66]).
- Outbound calls handle relative redirects, 204 answers and the response size limit correctly ([#70]).
- Decimals between -1 and 1 could be written as invalid JSON, such as `.50` ([#87]).
- Closing the database right after interrupting `quackapi_selfdispatch` could crash the process ([#86]).
- Reading models from Gin code gave some fields to the wrong model ([#63]).
- `PARAM x INTEGER DEFAULT -5` works. It was a syntax error ([#101]).
- Forms longer than 8 KB were refused ([#99]).
- `''` inside a quoted value means one quote in every statement, such as a route path or a `HEADER` name ([#101]).
The following came from comparing requests with FastAPI one by one, trying every statement with odd but valid syntax,
and testing the code that no test reached ([#135]).
- `extra := 'forbid'` now also refuses unknown fields when the handler reads `$body`, if the route declares its fields
  with `PARAM`.
- A request without a body to a handler that reads `$body` is reported at `["body"]`, and `/openapi.json` says that
  the body is required.
- No 422 shows a line of the handler's SQL any more, and with `hide_errors := true` it does not show the database's
  message either.
- Two operations of the API description could share an `operationId` when a route was named `job_status` or
  `job_result`.
- Lists passed to a `GET` route by an MCP tool or a GraphQL field arrived as one value with JSON text in it.
- With `error_format := 'problem'`, the `/jobs/...` paths and the 409s of writes were described in the other format.
- A `BODY SCHEMA` with `$ref`s to its own `$defs` made an API description with broken references.
- A masking policy that writes `"val"` in quotes works. It refused every request.
- `AFTER` middleware that is an `INSERT` without `RETURNING` no longer answers 500.
- A value that cannot be converted in a handler that takes nothing from the request answers 500. It answered 422,
  which blames the client.
- A definition that uses a table of the open transaction says that it has to wait for `COMMIT`.
- One ordinary request could shut down the whole database. A handler that used a parameter first in a struct and again
  elsewhere, such as `SELECT {'q': $x}, upper($x)`, ended in an internal error after which every statement was
  refused. The same went for streams, middleware, hooks, error handlers, `BASIC` sign-in queries and prepared
  statements outside Quackapi.
- A `STRUCT` parameter in a JSON body may leave out fields and have others. Before, a missing field damaged line
  breaks and quotes in the text of the rest, and an extra field was refused.
- Fractions inside lists, structs, maps and `BODY TYPE` are refused for whole numbers, not rounded.
- `GE`, `MIN_LENGTH`, `PATTERN` and the others hold for each element of a list from a JSON body, not for the list as
  text.
- A text column can be searched and filled with text that looks like a number, such as `1.5`, without a cast in the
  handler.
- Of several multipart fields or files with one name the last counts, name and content together.
- A blank field of an HTML form takes the parameter's default when the parameter is not text.
- `MULTIPLE_OF` is exact for large numbers.
- An empty multipart form is accepted. Before, it was a 400 without a message.
- `PARAM x, PARAM y`, `PARAM $x` and `DEFAULT 1+1` get a message that says what is wrong, and `STATUS 200.9`,
  `max_attempts = 3.7` and counts that are too large are refused.
- The API description says that a `JSON` parameter in a body may be any value, not only text.
- A `BIGNUM` or `TIMETZ` that a table API answered can be sent back, and `TIMETZ` works in a filter.
- Two result columns with the same name no longer lose a value: the second is sent as `id_1`, as `CREATE TABLE AS`
  names it.
- `WITH (stream := true)` with status 204 or 304 sent a body that broke the next answer on the connection; with only
  control columns it sent `[}]`.
- `WITH (stream := true)` sent two `Content-Type` headers when the handler set one, and answered `HEAD` for a large
  answer with 507.
- GraphQL sent `NaN` and `Infinity`, which are not JSON, and wrote timestamps and map keys inside arrays, maps, unions
  and JSON columns differently from routes.
- `row(…)` values are JSON arrays instead of text, and arrays in CSV and `sse_data` are JSON, like lists.
- An `Accept` header with an empty or unreadable part was answered 400; what cannot be read is now ignored.
- A `Range` header could turn a route's answer into an empty 416, after its write was saved. Only static files have
  ranges, and their 416 now says how long the file is.
- `location` percent-encodes spaces and text outside ASCII, and a line break in `location` or `set_cookie` is a 500
  instead of a header that silently goes missing.
- One route whose `BODY TYPE` names a dropped type no longer takes down `/openapi.json` and the MCP tool list.
- The API description: `BODY TYPE` fields that are lists, structs, enums or aliases have their type; `DEFAULT NULL`
  uses the null type of OpenAPI 3.1; two answers with the same status are one entry; 204, 304 and redirects have no
  content; `AS $sql` routes no longer say that they answer nothing; map, JSON and union columns of table APIs are no
  longer strings; HUGEINT and UBIGINT are no longer `int64`; arrays have their length and maps their value type.
- Some errors showed DuckDB's internal JSON instead of the message.
- A row with two `set_cookie` columns sent only the last cookie.
- A `Range` request through `CREATE MOUNT` was cut twice: a server behind it that answered 206 reached the client as
  416 or as the wrong bytes.
- A write is undone when its answer cannot be sent: too large, too late, not one row for `ENVELOPE object`, a bad
  `response_status` or header, or other columns than `RETURNS` says. The client got a 500, 504 or 507 although the
  change had been made.
- Table API: `PATCH`, `PUT` and `DELETE` change one row when the key column has a collation such as `NOCASE`, or
  `default_collation` is set. They changed or deleted every row with an equal key.
- Table API: `after` no longer leaves out rows without a key in a unique column that allows `NULL`.
- Table API: a `BIGNUM` column takes a JSON number.
- Webhooks send large and exact numbers with every digit they were given.
- `quackapi_get` and `quackapi_post` report a header that cannot be sent at once. They waited for the timeout, ten
  minutes by default.
- `quackapi_get('http://host:port')` asks for `/` instead of raising an error.
- A failed middleware writes its name and the reason to the log.
- A handler that fails with a 500 is logged once, and no longer as a 422 first.
- `quackapi_replay()` notices a redirect that goes elsewhere when the recorded address held a secret, and no longer
  says "too large" of an answer that was only not text.
- WebSocket: a message that is too large, a frame that breaks the protocol or a bad close code is answered with the
  matching close code instead of a cut connection, and a refused upgrade names the version that the server speaks.
- `quackapi_auths()` shows the header that an `HMAC` scheme reads.
- `PARAM x DEFAULT "hello"` kept the double quotes in the value.
- The API description and MCP tools put the values of a `DELETE` with `BODY TYPE` or `BODY SCHEMA` in the body only,
  not in the query as well.

### Removed

- `quackapi_apply_middleware`, an internal function that was callable by accident ([#101]).

## 0.2.0 (2026-10-27)

For DuckDB 2.0.0. Several functions were removed or renamed: read [how to upgrade](docs/MIGRATION.md) first.

### Added

- WebSockets, with `CREATE STREAM … WS` ([#57]).
- Endpoints that run the SQL they are sent, and `quackapi_selfdispatch` to do the same without HTTP
  ([#48], [#54], [#59]). See [SQL over HTTP](docs/guide/sql-over-http.md).
- `SCHEDULE` on a route, to run it on a timer as well ([#45]).
- Answers as native Parquet and Arrow, typed answers from `quackapi_post`, and `VARIANT` parameters ([#59]).
- A request log in a table, `quackapi_requests()` for recent requests, trace ids, and logging of chosen headers with
  secrets removed ([#30], [#34], [#35], [#36], [#37], [#38], [#41]).
- A choice between gzip and zstd ([#31]), and a time limit for outbound calls ([#50]).

### Changed

- `quackapi_serve` leaves DuckDB's `memory_limit` and row order setting alone unless you set them ([#55]), and keeps
  DuckDB's own logging on if you had turned it on ([#33]).
- Policies cover more ways to reach a table, and refuse what they cannot check ([#58]).

### Removed

- `quackapi_fetch`, `quackapi_parallel_fetch`, the `pg_dsn` option and the framework-specific import functions
  ([#58]). [How to upgrade](docs/MIGRATION.md) lists what to use instead.

## 0.1.3 (2026-09-23) and 0.1.2 (2026-07-29)

For DuckDB 1.5. 0.1.2 added Windows. These versions have no detailed notes.

## 0.1.1 (2026-07-25)

The first version with [downloadable files](https://github.com/asubbarao/quackapi/releases/tag/v0.1.1), for
DuckDB 1.5.4.

[#30]: https://github.com/asubbarao/quackapi/pull/30
[#31]: https://github.com/asubbarao/quackapi/pull/31
[#33]: https://github.com/asubbarao/quackapi/pull/33
[#34]: https://github.com/asubbarao/quackapi/pull/34
[#35]: https://github.com/asubbarao/quackapi/pull/35
[#36]: https://github.com/asubbarao/quackapi/pull/36
[#37]: https://github.com/asubbarao/quackapi/pull/37
[#38]: https://github.com/asubbarao/quackapi/pull/38
[#41]: https://github.com/asubbarao/quackapi/pull/41
[#45]: https://github.com/asubbarao/quackapi/pull/45
[#48]: https://github.com/asubbarao/quackapi/pull/48
[#50]: https://github.com/asubbarao/quackapi/pull/50
[#54]: https://github.com/asubbarao/quackapi/pull/54
[#55]: https://github.com/asubbarao/quackapi/pull/55
[#57]: https://github.com/asubbarao/quackapi/pull/57
[#58]: https://github.com/asubbarao/quackapi/pull/58
[#59]: https://github.com/asubbarao/quackapi/pull/59
[#60]: https://github.com/asubbarao/quackapi/pull/60
[#62]: https://github.com/asubbarao/quackapi/pull/62
[#63]: https://github.com/asubbarao/quackapi/pull/63
[#64]: https://github.com/asubbarao/quackapi/pull/64
[#66]: https://github.com/asubbarao/quackapi/pull/66
[#70]: https://github.com/asubbarao/quackapi/pull/70
[#74]: https://github.com/asubbarao/quackapi/pull/74
[#76]: https://github.com/asubbarao/quackapi/pull/76
[#77]: https://github.com/asubbarao/quackapi/pull/77
[#78]: https://github.com/asubbarao/quackapi/pull/78
[#81]: https://github.com/asubbarao/quackapi/pull/81
[#86]: https://github.com/asubbarao/quackapi/pull/86
[#87]: https://github.com/asubbarao/quackapi/pull/87
[#88]: https://github.com/asubbarao/quackapi/pull/88
[#90]: https://github.com/asubbarao/quackapi/pull/90
[#95]: https://github.com/asubbarao/quackapi/pull/95
[#96]: https://github.com/asubbarao/quackapi/pull/96
[#101]: https://github.com/asubbarao/quackapi/pull/101
[#104]: https://github.com/asubbarao/quackapi/pull/104
[#109]: https://github.com/asubbarao/quackapi/pull/109
[#110]: https://github.com/asubbarao/quackapi/pull/110
[#97]: https://github.com/asubbarao/quackapi/pull/97
[#92]: https://github.com/asubbarao/quackapi/pull/92
[#100]: https://github.com/asubbarao/quackapi/pull/100
[#112]: https://github.com/asubbarao/quackapi/pull/112
[#99]: https://github.com/asubbarao/quackapi/pull/99
[#107]: https://github.com/asubbarao/quackapi/pull/107
[#98]: https://github.com/asubbarao/quackapi/pull/98
[#122]: https://github.com/asubbarao/quackapi/pull/122
[#128]: https://github.com/asubbarao/quackapi/pull/128
[#135]: https://github.com/asubbarao/quackapi/pull/135
[#111]: https://github.com/asubbarao/quackapi/pull/111
[#94]: https://github.com/asubbarao/quackapi/pull/94
[#93]: https://github.com/asubbarao/quackapi/pull/93
[#108]: https://github.com/asubbarao/quackapi/pull/108
[#105]: https://github.com/asubbarao/quackapi/pull/105
