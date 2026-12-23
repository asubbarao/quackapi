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
a queue worker or another process; a normal `quackapi_post` call waits for the
whole upstream response and does not forward its incremental output as SSE.

### Send only what is new

`$last_id` is the `id` of the last event the client got. A stream that filters on it sends each row once: every poll
goes on from the event before, and a browser that reconnects sends the id back as `Last-Event-ID`. It is NULL until
the first event, unless the client passes one.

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
  422 (a missing or invalid parameter), 503 (too many open sessions).
  A plain HTTP request to a WS path gets 426.
- Open SSE and WebSocket sessions do not use up the workers that answer requests. Up to `max_streams` (1,000 unless
  you set it) can be open at once. On Windows each holds a worker, and at most half of `worker_threads` can be open.
- A failed SELECT closes with 1011 and the error as the reason; going past
  `max_response_bytes` for the whole session closes with 1009.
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
- When the token or API key that opened a stream expires, or the key is revoked, the stream ends: SSE closes, a
  WebSocket closes with 1008 `token expired` or `API key expired or revoked`. The client signs in again and reconnects.
- Opening a stream counts as one request of an [API key](api-keys.md)'s quota, however long it stays open.
- `$claims_<name>` comes only from the checked credential. On a public stream it is NULL, whatever the query says.
- [Policies](policies.md) see the claims, so a stream can read a protected table.
- [Middleware](../MIDDLEWARE.md) runs too: `BEFORE` when a stream opens, and it can refuse it; `AFTER` once when it
  ends, with `$status` 200 (SSE) or 101 (WebSocket) and the length of the session in `$elapsed_ms`.

A stream without `REQUIRE` is public.

---

## Notes

- Streams are **not** listed in `quackapi_routes()` — use `quackapi_streams()`.
- Path must start with `/`.
- Ordinary routes win over an SSE stream on the same path; a WebSocket upgrade only ever reaches WS streams.

```sql
DROP STREAM ticks;
```

---

## Next

- [Policies](policies.md)  
- [Static files](static-files.md)
