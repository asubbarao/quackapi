# CREATE STREAM — Server-Sent Events (SSE) and WebSocket

Push a live event stream over HTTP with `text/event-stream`. Each result row becomes one SSE event (`id:` + `data:` JSON).
`WS` serves the same rows over a [WebSocket](#websocket).

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## Basic stream

```sql
CREATE STREAM ticks GET '/ticks' AS
SELECT i AS id, 'tick' AS msg FROM range(3) t(i);
```

```sh
curl -N http://127.0.0.1:8000/ticks
```

Live output:

```text
Content-Type: text/event-stream

id: 0
data: {"id":0,"msg":"tick"}

id: 1
data: {"id":1,"msg":"tick"}

id: 2
data: {"id":2,"msg":"tick"}
```

Multiple rows (including `UNION ALL`) each become an event:

```sql
CREATE STREAM once GET '/once' AS
SELECT 1 AS id, 'a' AS msg
UNION ALL
SELECT 2 AS id, 'b' AS msg;
```

---

## Name the event, set its id

Columns that start with `sse_` become the fields of the event. The others are its JSON data.

| Column | Becomes |
|---|---|
| `sse_event` | `event:`, the name that `addEventListener` waits for |
| `sse_id`, or `id` | `id:` |
| `sse_retry` | `retry:`, in milliseconds |
| `sse_comment` | a comment line, which clients ignore; useful to keep a connection open |
| `sse_data` | `data:` as it is, instead of the JSON of the other columns |

## Events from a route

`FORMAT sse` on an ordinary route sends its rows as events while the query runs. It works with `POST` and a body, as
chat interfaces use it, and with everything else a route has:

```sql
CREATE ROUTE count POST '/count' FORMAT sse PARAM upto INTEGER LE 1000 AS
SELECT 'tick' AS sse_event, i AS n FROM range($upto) t(i);
```

```sh
curl -N -X POST http://127.0.0.1:8000/count -H 'Content-Type: application/json' -d '{"upto":2}'
# event: tick
# data: {"n":0}
#
# event: tick
# data: {"n":1}
```

Each row is sent as soon as DuckDB has it, so a slow step does not hold back the rows before it. This needs DuckDB to
have more than one thread; with `SET threads = 1` rows come in groups. DuckDB may also wait for all rows, for example
when it sorts them.

The connection ends with the last row. For rows that keep coming, use `CREATE STREAM` with an interval.

---

## Polling interval

For long-lived “keep selecting” streams, set an interval:

```sql
CREATE STREAM live GET '/live' WITH (interval='1s') AS
SELECT now() AS ts;

-- bare number = seconds
CREATE OR REPLACE STREAM live GET '/live' WITH (interval=2) AS
SELECT 1 AS n;

-- milliseconds
CREATE OR REPLACE STREAM live GET '/live' WITH (interval='250ms') AS
SELECT 1 AS n;
```

```sql
SELECT name, method, pattern, transport, interval_ms, handler
FROM quackapi_streams();
-- transport is 'sse' (GET) or 'ws' (WS)
```

An interval stream can expose progress that a separate worker persists in a
table:

```sql
CREATE STREAM job_progress GET '/jobs/:job_id/events' WITH (interval='500ms') AS
SELECT status, percent, updated_at
FROM job_status
WHERE job_id = $job_id::BIGINT;
```

Each poll reads the latest row. This is useful for long-running work started by
a queue worker or another process. To pass on what another service sends while it
sends it, such as an LLM's answer, use
[`quackapi_fetch_events`](call-other-services.md#an-llms-answer-while-it-is-being-written).

### Send only what is new

`$last_id` is the `sse_id`, or `id`, of the last event the client got. A stream that filters on it sends each row once:
every poll goes on from the event before, and a browser that reconnects sends the id back as `Last-Event-ID`. It is NULL until
the first event, unless the client passes one as `?last_id=`. When a request has both, `Last-Event-ID` counts, because
a browser reconnects to the same address. In a WebSocket every poll or message goes on in the same way; a client that
reconnects passes `?last_id=` itself.

A stream that has had nothing to send for 15 seconds sends an empty comment, which browsers ignore. It keeps proxies from
closing the connection, and shows the server that a client is gone.

```sql
CREATE STREAM new_orders GET '/orders/new' WITH (interval='250ms') AS
SELECT id, item, total FROM orders WHERE id > coalesce($last_id::BIGINT, 0) ORDER BY id;
```

---

## WebSocket

`WS` in place of `GET` serves the same SELECT over a WebSocket. Each row is one
JSON text frame, the same object an SSE event carries in `data:`.

```sql
-- Push: send the rows, then close. With an interval, re-run until the client leaves.
CREATE STREAM ticks_ws WS '/ws/ticks' WITH (interval='1s') AS
SELECT now() AS ts;

-- Reply: a SELECT that uses $message runs once per client message.
CREATE STREAM chat WS '/rooms/:room' AS
SELECT $room AS room, $nick AS nick, upper($message) AS said;
```

```js
const ws = new WebSocket('ws://127.0.0.1:8000/rooms/lobby?nick=ada');
ws.onmessage = (e) => console.log(JSON.parse(e.data)); // {room:"lobby",nick:"ada",said:"HELLO"}
ws.onopen = () => ws.send('hello');
```

- Path captures, query parameters, `$request_id`, `$trace_id` and `$span_id` bind as for SSE.
  `$message` binds the client's text, cast to the type the SELECT expects; a message
  that does not cast is answered with the 422 JSON body and the session continues.
- An upgrade that cannot proceed is answered over HTTP before switching protocols:
  404 (no WS stream at the path, even where a GET route or static file exists),
  401 (no valid credential where the stream has `REQUIRE`),
  403 (policy, a missing [scope](api-keys.md#scopes), or a browser `Origin` that is neither this server nor in `cors_origins`),
  422 (a missing or invalid parameter), 503 (too many open sessions). A stream without `$message` runs its SELECT
  before that too, so its first failure is an HTTP answer: what `quackapi_error` says, or 500.
  A plain HTTP request to a WS path gets 426.
- Open SSE and WebSocket sessions do not use up the workers that answer requests. Up to `max_streams` (1,000 unless
  you set it) can be open at once. On Windows each holds a worker, and at most half of `worker_threads` can be open.
- Later, `quackapi_error(404, '…')` closes with 4000 plus the status, here 4404, and its text as the reason. Any other
  failed SELECT closes with 1011 and the error as the reason, or `Internal Server Error` with `hide_errors`; going
  past `max_response_bytes` for the whole session closes with 1009.
- `quackapi_stop` closes open sessions within 100 ms. A client that stops partway
  through a frame is dropped after the serve `read_timeout_sec`.
- The access log gets one row when each session ends: status 101 for WebSocket, 200 for SSE.

---

## Who may open a stream

`REQUIRE`, [`SCOPE`](api-keys.md#scopes) and `GROUP` work as on a route. A group gives the stream its prefix, its auth,
its scopes and its middleware.

```sql
CREATE AUTH session AS JWT ( SECRET 'at-least-32-random-bytes-go-here', COOKIE '__Host-session' );

CREATE STREAM my_jobs GET '/my/jobs' REQUIRE session WITH (interval='1s') AS
SELECT id, status FROM jobs WHERE owner = $claims_sub;
```

- The credential is checked before anything runs. Without a valid one the answer is 401, for a WebSocket too.
- A browser's `EventSource` and `WebSocket` cannot send an `Authorization` header. Give the scheme a
  [cookie](auth.md#your-own-sessions).
- When the stream or its auth scheme is replaced or dropped, or a policy on its tables changes, open connections end: SSE closes, a
  WebSocket closes with 1012. The client reconnects and gets what holds now.
- When the token or API key that opened a stream expires, or the key is revoked, the stream ends: SSE closes, a
  WebSocket closes with 1008 `token expired` or `API key expired or revoked`. The client signs in again and reconnects.
- Opening a stream counts as one request of an [API key](api-keys.md)'s quota, however long it stays open.
- `$claims_<name>` comes only from the checked credential. On a public stream it is NULL, whatever the query says.
- [Policies](policies.md) see the claims, so a stream can read a protected table.
- [Middleware](../MIDDLEWARE.md) runs too: `BEFORE` when a stream opens, and it can refuse it; `AFTER` once when it
  ends, with `$status` 200 (SSE) or 101 (WebSocket) and the length of the session in `$elapsed_ms`.

A stream without `REQUIRE` is public.

---

## Refuse from the SELECT

`quackapi_error` works as [in a route](headers-cookies-redirects.md#errors-from-a-handler) until the first event is
sent: the client gets the status. After that it ends the stream. An `EventSource` then reconnects, and gets the status.

```sql
CREATE STREAM job_events GET '/jobs/:id/log' WITH (interval = '500ms') AS
SELECT CASE WHEN found THEN status ELSE quackapi_error(404, 'No such job') END AS status
FROM (SELECT count(*) > 0 AS found, any_value(status) AS status FROM jobs WHERE id = $id::INTEGER);
```

To check something apart from the rows, use [`BEFORE` middleware](../MIDDLEWARE.md): it always runs, once, before the
stream opens.

---

## Notes

- Streams are **not** listed in `quackapi_routes()` — use `quackapi_streams()`.
- Path must start with `/`.
- Of two streams that match, the one that says more about the path wins, as with routes: `/events/admin` over
  `/events/:topic`.
- Ordinary routes win over an SSE stream on the same path; a WebSocket upgrade only ever reaches WS streams.

```sql
DROP STREAM ticks;
```

---

## Next

- [Policies](policies.md)  
- [Static files](static-files.md)
