# Monitoring: slow requests, metrics and traces

Everything here is a DuckDB function, so you can ask in the server's own shell, put a route in front of it, or join it
with your own tables. It is on from the start, except for sending traces, which needs an address to send them to.

| Question | Ask |
|---|---|
| Which routes are slow or failing right now? | `FROM quackapi_route_stats();` |
| Where did the time of a request go? | [Stage times](#where-the-time-goes) |
| Why is this route slower than that one? | [Execution paths](#why-a-route-is-fast-or-slow) |
| What is happening this second? | [Live tail](#a-live-tail-of-requests) |
| How do I get graphs and alerts? | [Prometheus](#prometheus) |
| What did one click do across all my services? | [OpenTelemetry](#opentelemetry-traces) |

## Where the time goes

`quackapi_requests()` splits each request into stages. They run in this order and add up to `duration_ms`. A stage the
request never reached is NULL.

| Column | What happens in it |
|---|---|
| `route_ms` | Finding the route |
| `auth_ms` | Sign-in, rate limit and row policies |
| `setup_ms` | Opening a connection, and middleware that runs before the handler |
| `params_ms` | Reading values from the path, query, headers, cookies and body |
| `sql_prepare_ms` | Learning the handler's parameters. Close to zero after the first request |
| `bind_ms` | Checking and converting each value |
| `sql_execute_ms` | The handler's SQL, including planning it |
| `encode_ms` | Writing the rows as JSON or another format |
| `finish_ms` | Middleware that runs after the handler, response headers and compression |

[The admin page](admin-page.md) draws them for each request.

```sql
-- The slowest requests of the last ones, and what they spent their time on
SELECT path, status, duration_ms, sql_execute_ms, encode_ms, execution_path
FROM quackapi_requests() ORDER BY duration_ms DESC LIMIT 10;
```

The clock starts when a worker takes the request and stops when the answer is ready to send. Waiting for a free worker
comes before that: `waiting_requests` in `quackapi_servers()` shows it. For an answer that is sent while its query runs,
the time until the last row is `sql_execute_ms`. Event streams and WebSockets have no stage times.

An access-log table can have any of these columns; those it has are filled in.

### What the user waited

The server only sees its own part. [`examples/browser-timing`](../../examples/browser-timing/README.md) keeps the
browser's timings beside it and shows, for each request, how much of the wait was SQL, network, download or the browser.

### Timings in the browser

```sql
FROM quackapi_serve(8000, server_timing := true);
```

Every answer then says how long the server took, in a header that the browser's developer tools draw under *Timing* and
that a page's own JavaScript can read:

```http
Server-Timing: request;desc="0199f1c2-7f0a-7c39-9b1e-2f6d5a0c8e11";dur=6.204, sql;dur=4.871
```

`request` has the request ID and all of the server's milliseconds, up to the moment the answer starts. `sql` is the
handler's SQL. It is missing when none ran, and when the answer is sent while its query still runs. A page on another
origin sees the header only when the answer also has a `Timing-Allow-Origin` header.

It is off by default, because it tells everyone who may call a route how long the work inside took, without the noise of
the network. A stranger can learn from that whether an account exists, when a wrong password takes longer than an unknown
name, whether an answer came from a cache, and which requests cost you the most. Turn it on where the callers are your
own people, or while you look for something slow.

## Why a route is fast or slow

DuckDB plans a query each time it runs, and for a small query that costs more than the work. Quackapi skips it where it
can. `quackapi_routes()` says what happens to each route, and what stands in the way of a faster path:

```sql
SELECT name, execution_path, execution_path_reason FROM quackapi_routes();
-- item   | index_lookup | Finds its rows through an index, without DuckDB's optimizer.
-- search | planned      | DuckDB plans it once per request, because no indexed column is compared with =.
```

| `execution_path` | What runs |
|---|---|
| `direct` | A `SELECT` of plain expressions with no table: computed without a query |
| `index_lookup` | One table, `WHERE` an indexed column `=` a value: DuckDB's index scan without its optimizer |
| `postgres` | One `postgres_query` call, sent without planning a DuckDB query ([guide](postgres.md)) |
| `planned` | A normal DuckDB query, planned once per request |
| `replanned` | Planned twice per request. The reason says what keeps quackapi from remembering the parameters |
| `request_sql` | `AS $sql`: the SQL comes with the request |

NULL means that the route cannot answer at all, and the reason has the error. To find out, quackapi plans the handlers
but runs none. A query that does not read these two columns does not do that work.

`quackapi_requests()` has the path each request took. It can differ from the listing. The first request to a route, and
the first after a table or view changed, is `replanned`, because that is when quackapi learns the handler's parameters.
An index lookup that matches many rows goes to DuckDB's own planner after all.

## A live tail of requests

Every request in `quackapi_requests()` has a `seq`, which only goes up. `after := n` returns the requests that came
later. With [`$last_id`](stream.md#send-only-what-is-new) that makes an event stream which sends each request once:

```sql
CREATE STREAM request_tail GET '/admin/requests' REQUIRE scraper WITH (interval='250ms') AS
SELECT seq AS id, received_at, method, path, status, duration_ms, execution_path
FROM quackapi_requests(after := $last_id);
```

```sh
curl -N -H 'X-API-Key: choose-a-long-key' http://127.0.0.1:8000/admin/requests
```

It starts with the requests still in memory (the last 10,000, or `request_ring`) and then follows. Add a `WHERE` to see
only errors or one route. A stream over other people's requests should not be public, so this one takes the API key
made [below](#prometheus) ([sign-in](auth.md)).

## Prometheus

```sql
CREATE AUTH scraper AS API_KEY;
SELECT * FROM quackapi_add_api_key('scraper', 'choose-a-long-key', 'prometheus');

CREATE ROUTE metrics GET '/metrics' REQUIRE scraper AS
SELECT quackapi_metrics_text() AS text;
```

```yaml
scrape_configs:
  - job_name: quackapi
    static_configs: [{targets: ['127.0.0.1:8000']}]
    http_headers:
      X-API-Key: {secrets: ['choose-a-long-key']}
```

Without `REQUIRE`, anyone can read it. `http_headers` needs Prometheus 2.55 or later.

| Metric | Labels |
|---|---|
| `quackapi_requests_total` | `port`, `route`, `path`, `result` (`ok`, `client_error`, `server_error`) |
| `quackapi_request_duration_seconds` (histogram) | `port`, `route`, `path` |
| `quackapi_request_stage_seconds_total` | `port`, `route`, `path`, `stage` |
| `quackapi_workers`, `quackapi_workers_busy`, `quackapi_requests_waiting` | `port` |
| `quackapi_connections_open`, `quackapi_connections_rejected_total`, `quackapi_streams_open` | `port` |
| `quackapi_start_time_seconds` | `port` |
| `quackapi_telemetry_exported_total`, `quackapi_telemetry_dropped_total` | `port`, `sink` |
| `quackapi_mount_target_up`, `quackapi_mount_target_open_requests`, `quackapi_mount_target_requests_total`, `quackapi_mount_target_failures_total` | `mount`, `target` ([servers behind a mount](from-fastapi.md#several-servers-behind-one-mount)) |
| `quackapi_duckdb_memory_bytes`, `quackapi_duckdb_memory_limit_bytes` | |

`path` is the route's pattern, such as `/items/:id`, never the address a client asked for. No metric holds SQL, values
or client addresses.

```promql
# 99th percentile per route, and the share of time spent in SQL
histogram_quantile(0.99, sum by (le, route) (rate(quackapi_request_duration_seconds_bucket[5m])))
sum by (route) (rate(quackapi_request_stage_seconds_total{stage="execute"}[5m]))
  / sum by (route) (rate(quackapi_request_duration_seconds_sum[5m]))
```

`quackapi_metrics()` has the same numbers as rows, for your own metrics to join. To add some, write lines below the
built-in ones:

```sql
CREATE OR REPLACE ROUTE metrics GET '/metrics' REQUIRE scraper AS
SELECT quackapi_metrics_text() || '# TYPE orders_open gauge' || chr(10) || 'orders_open ' || count(*) || chr(10) AS text
FROM orders WHERE status = 'open';
```

A scrape is a request like any other, so it waits when every worker is busy.

## OpenTelemetry traces

```sql
FROM quackapi_serve(8000,
  otlp_endpoint := 'http://localhost:4318',
  service_name := 'shop',
  service_version := '1.4.2');
```

This sends one span per request and one for each of its stages to any collector that takes OTLP over HTTP, such as the
OpenTelemetry Collector, Jaeger, Tempo, or a hosted service.

| Option | Default | |
|---|---|---|
| `otlp_endpoint` | empty: nothing is sent | The collector's address. `/v1/traces` is added unless it is there |
| `otlp_headers` | none | `MAP {'Authorization': 'Bearer ...'}`, for a collector that asks for credentials |
| `trace_sample` | 1 | The share of traces to send, from 0 to 1 |
| `service_name` | `quackapi` | How this server is called in the trace viewer |
| `service_version` | not sent | Which release of it this is, such as `'1.4.2'` or a commit, so that traces before and after a deployment can be told apart |

A request that arrives with a W3C `traceparent` header joins the caller's trace, and the caller decides whether it is
sent. `trace_sample` is for the others. To go on with the trace in the next service, pass it along:

```sql
CREATE ROUTE checkout POST '/checkout' AS
SELECT status, body FROM quackapi_post('http://payments:9000/charge', $body::VARCHAR,
  headers := MAP {'traceparent': '00-' || $trace_id || '-' || $span_id || '-01'});
```

Spans hold the method, route pattern, status, request ID, execution path and row count. They never hold the address the
client asked for, its query string, client addresses, SQL or values.

Spans leave in batches, at most a second later, on a thread of their own. When the collector is down they are dropped,
not kept, and requests go on as before. `quackapi_telemetry_status()` shows what was sent, what was dropped and the last
error. Stopping a server can take up to 5 seconds longer while a collector does not answer.

No collector? `quackapi_spans()` has the spans of the requests in memory:

```sql
SELECT name, start_time, duration_ms FROM quackapi_spans()
WHERE trace_id = '4bf92f3577b34da6a3ce929d0e0e4736' ORDER BY start_time;
```
