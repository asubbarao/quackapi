# Request budgets and admission limits

Every request has a time limit for its SQL, `query_timeout_ms`, and one for each
read from and write to the socket. `TIMEOUT` on a route replaces both for that
route, so it can take more or less time than the server allows the others.

```sql
SELECT * FROM quackapi_serve(
  8000, host := '127.0.0.1',
  query_timeout_ms := 30000,
  max_response_bytes := 16777216,
  max_pending_requests := 10000
);

SELECT status, body FROM quackapi_request(
  'GET', '/report', query_timeout_ms := 1000, max_response_bytes := 1048576
);
```

The defaults are a 30-second execution budget, a 16 MiB response cap, 10,000
open connections beyond one per worker and 1,000 open streams. Configure the
defaults with `quackapi_query_timeout_ms`, `quackapi_max_response_bytes`,
`quackapi_max_pending_requests` and `quackapi_max_streams`, or pass the named server options. In-process
requests accept the execution and response options too. All limits must be
positive; their maximum values are one day, 1 GiB, and 100,000 pending requests or streams.

A shared watchdog interrupts an active DuckDB connection when its budget
expires. Middleware and GraphQL inherit the request budget; outbound HTTP
workers inherit the current deadline. An expired ordinary request returns 504.
An oversized ordinary response returns 507. JSON rows are encoded once while
fetching DuckDB result chunks, with the exact JSON byte count checked before
each row is appended. Arrow responses collect the rows into record batches of
about 1 MiB and check the encoded size after each. Both formats retain the
completed HTTP body in memory unless the route has `WITH (stream := true)`. An
[Arrow request body](guide/request-bodies.md#arrow-many-rows-at-once) may take no
more than `max_request_bytes` before and after decompression.

Files of a [`PARAM ... FILE`](guide/request-bodies.md#large-files-on-disk) and the bodies of `BODY CSV`, `NDJSON` and
`PARQUET` are written to disk as they arrive. They take no memory, so the `max_request_bytes` of the route may be higher
than that of the server: a 2 GiB upload raised the peak memory of a server by 1 MiB. A larger body is a 413, before it is read when `Content-Length` says so. Uploads that would leave
less than 64 MiB on the disk are a 507. How much all uploads take together is not limited otherwise: it is at most the
limit of the route times the requests that send at the same time, so use `RATE LIMIT` and `REQUIRE` on such a route.

The completed uncompressed body is
checked before compression. The response cap does not replace DuckDB's
`memory_limit`: query operators and materialized results can allocate memory
before serialization.

Parquet output consumes native result chunks without executing the handler
again. It appends those chunks to a temporary staging table and uses DuckDB
2.0's submitted native `COPY` query to write a temporary file. The completed file
size is checked before allocating the HTTP body; both temporary objects are
removed on success or failure. The staging data and file can grow before this
final encoded-size check, so DuckDB memory and temporary-storage limits still
matter.

`quackapi_selfdispatch` and `quackapi_request` run SQL inside the caller's
query, often on the caller's thread, so each call inside another uses more of
one stack. Together they nest up to `quackapi_max_nesting_depth` levels (default
32). Past it a dispatch returns a 422 receipt and a request returns status 508,
without running anything, so a statement or route that calls itself ends instead
of overflowing the stack. The outermost caller's value applies to the whole
chain; nested SQL cannot raise it. A call sent through `quackapi_post` or
`quackapi_get` starts a new chain on a server worker, where the worker count
bounds it. A chain that is about to run out of stack goes on on a thread with
8 MB, so the limit holds on every platform, whatever the size of its threads.

`quackapi_selfdispatch` collects native `rows` and `columns` before JSON
serialization. The serialized native result is checked incrementally against
the response cap, including schema and row-list overhead. Typed
`quackapi_post(..., response_format := 'arrow'|'parquet')` applies the same check
while decoding. The incoming HTTP body is buffered before its size check; the
cap is not a transport-level download or heap-allocation limit. A decode failure
retains the original HTTP status and bytes, records `error`, and leaves typed
fields NULL. The enclosing request's deadline and response cap take precedence
over session defaults.

DuckDB does not wait for a row that another transaction is writing; it fails the
later statement. A route handler that fails this way is run again until it
succeeds, for up to 5 seconds within the request's time budget, and answers
**409** with `Retry-After` if the row is still held. This includes routes with
several statements and with `IDEMPOTENT`.

A handler whose work a rollback might not undo runs once and answers 409 at
once: one that calls `quackapi_post`, `quackapi_selfdispatch`,
`quackapi_enqueue` or another volatile function, or a table function, such as
`read_csv`. These are allowed, because they only make values: `random`, `uuid`
and its variants, `nextval`, `currval`, `error`, `quackapi_error`,
`quackapi_sign_token`, `quackapi_verify_auth` and `quackapi_hash_password`, and
the table functions `range`, `generate_series`, `unnest`, `json_each` and `json_tree`. SQL sent to
an exec route or to `quackapi_selfdispatch` is never run again.

DuckDB misses some conflicts, and then an update is lost. See
[how to write updates](guide/routes-and-params.md#when-requests-write-at-the-same-time).

An attached SQLite file has one writer at a time, and its `database is locked`
error is handled the same way. Put a file that requests write to in WAL mode
(`PRAGMA journal_mode = WAL`, once, with any SQLite client). In SQLite's default
mode readers and the writer block each other, so concurrent writes are slow and
some still answer 409.

PostgreSQL access uses DuckDB's `postgres` extension and its connection and
query controls. The former quackapi-specific `pg_dsn` execution path is removed.

The HTTP server keeps at most `worker_threads + max_pending_requests` connections
open, and up to `max_streams` streams besides. On Linux and macOS `quackapi_serve`
raises the process's own limit on open files (`ulimit -n`) as far as the system lets
it. If that is still too low for all of these, it accepts fewer connections, so that
queries can always open the files they need. Connections past the limit are closed;
the admission mechanism does not promise an HTTP 503 response. A stream past
`max_streams` gets one.

The others wait for a worker for as long as it takes; `keep_alive_timeout_sec` closes
only connections with no request waiting. Lower `max_pending_requests` to turn clients
away instead of letting them wait. What happens when slow requests hold up the workers
is in [Running a server](guide/running-a-server.md#how-many-requests-at-once).

SSE applies a finite execution budget to each query/fetch operation and a
cumulative output cap. Once headers have been sent, a limit closes the stream;
it cannot change its HTTP status. The initial result is retained for streaming,
so starting a stream executes its query once. An answer from a route `WITH (stream := true)` has the execution
budget for each piece and no output cap. Long-lived idle streams are not
terminated merely because the ordinary request budget elapsed.

Cancellation is cooperative. DuckDB operators must observe interruption, and
extensions must honor their I/O timeouts. This is not a process-level CPU or
memory sandbox for arbitrary native extensions.

## Rate-limit identity

Buckets belong to a DuckDB instance and are cleared when their route is replaced
or dropped. Fixed windows use a monotonic clock. A route remembers at most
100,000 clients; the next one takes the place of the client whose window ends
first. IPv6 clients are counted by their /64 network, because a client can
choose any address in it.

Authenticated `BY token` and `BY key` limits use the verified subject when
available, otherwise a credential digest. Equivalent accepted Bearer spelling
and API-key header encodings share a quota. Public routes and invalid credentials
use the peer IP, so an arbitrary caller-supplied token cannot create a fresh
quota. Raw credentials are not retained in limiter keys. Separate processes
still have separate quotas; this is not a distributed rate limiter.

See `test/sql/quackapi_resource_limits.test` for timeout, post-cancellation
recovery, response-size, configuration, and credential-normalization regressions.

Outbound keep-alive pooling retains at most 256 idle clients across at most
256 host entries, with a five-minute idle expiry checked on pool activity.
These are idle-pool limits; they do not cap all concurrently active outbound
requests or the size of an upstream response.

## Upload limits and disconnects

The server `max_request_bytes` option (or `quackapi_max_request_bytes` setting)
is a hard ceiling, default 8 MiB and maximum 1 GiB. A route may opt into a larger
or smaller limit with `WITH (max_request_bytes := ...)`. Its effective limit is
the smaller of the route limit and server ceiling. Routes with no override keep
8 MiB even when the server ceiling is raised. The header/body reader enforces
this for Content-Length and chunked transfers; supported request decompression
is also bounded. Unsupported request content encodings return 415.

A JSON request body may nest objects and arrays 256 levels deep; a deeper one is
a 422. DuckDB converts JSON to `VARIANT` by recursion, so without a limit one
request could overflow the stack and end the process.

`cancel_on_disconnect := true` on `quackapi_serve` enables ordinary-route
cancellation on downstream socket EOF. The default is false to preserve clients
that intentionally half-close writes before reading their response. A shared
watchdog interrupts the query and shuts down an active pooled plain-HTTP POST
socket; it does not allocate a thread for each request. HTTPS backends have no
portable abort method in DuckDB's public HTTPClient interface and remain bounded
by their per-call timeout. A closed upstream connection does not guarantee that
a remote generation job stops; use the upstream job-cancellation API for that.

The community `httpfs_timeout_retry` extension controls filesystem operations
(open/read/write, listing and metadata). It does not wrap quackapi's direct
pooled POST calls. Use `timeout_ms` on `quackapi_post` for those, with an outer
query budget large enough for generation. Its explicit value overrides the
session's outbound default but never extends the outer budget.
