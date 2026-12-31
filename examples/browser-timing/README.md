# Is it the SQL or the network?

The server's log says a request took 5 ms. The user waited 300. This example keeps both numbers for every request of a
page, and cuts the user's wait into parts that add up to it.

```sh
cd examples/browser-timing
duckdb timings.duckdb -f app.sql
```

Open <http://127.0.0.1:8000/static/index.html>. The page asks for one order, a slow report, a large export, and twelve
small charts at once. Wait five seconds, stop the server with Ctrl-C, and look:

```sql
-- duckdb timings.duckdb
PIVOT (SELECT route, part, ms FROM request_waits)
ON part IN ('browser queue', 'network', 'sql', 'rest of the server', 'download')
USING round(median(ms))::INTEGER GROUP BY route ORDER BY route;
```

This is a run with Chromium over a network that was slowed down on purpose, by 100 ms there and back and to 2 MB a
second. All numbers are milliseconds:

| route | browser queue | network | sql | rest of the server | download |
|-------|--:|--:|--:|--:|--:|
| assets | 4 | 102 | 0 | 2 | 1 |
| chart | 81 | 103 | 56 | 1 | 0 |
| export | 1 | 110 | 6 | 46 | 213 |
| order_get | 1 | 103 | 1 | 2 | 1 |
| report | 1 | 103 | 95 | 2 | 0 |

Each route needs something else. Faster SQL helps `report` and does nothing for `order_get`. `export` should send
less, or in pages. `chart` should be one request instead of twelve: a browser opens six connections to a server that
speaks HTTP/1.1, so six charts wait for the first six.

| Part | What happens in it |
|------|--------------------|
| `browser queue` | Waiting for a free connection, or opening one |
| `network` | The way there and back. A wait for a free worker of the server counts here too: `waiting_requests` in [`quackapi_servers()`](../../docs/guide/monitoring.md#where-the-time-goes) shows whether there is one |
| `sql` | The handler's SQL |
| `rest of the server` | Everything else in quackapi, such as sign-in, checks and writing JSON |
| `download` | From the first byte of the answer to the last |

## Use it in your own app

1. Copy `timings.sql` next to your app and `static/timings.js` into your [static folder](../../docs/guide/static-files.md).
2. After your routes: `.read timings.sql`.
3. In each page: `<script src="/static/timings.js" defer></script>`.

`browser_timings` has one row per request, with the page it came from. `browser_metrics` has the same numbers one per
row, as `(observed_at, source, name, labels, value)`, the [shape](https://github.com/asubbarao/bench-runner/blob/main/docs/METRICS.md)
that bench-runner's results have too.

## How it works

1. A [middleware](../../docs/MIDDLEWARE.md) puts the request ID in a `Server-Timing` header, the one answer header that
   a page's own timings show.
2. `timings.js` reads the browser's timings and sends them to `POST /browser-timings` every five seconds and when the
   page is hidden.
3. That route looks the ID up in [`quackapi_requests()`](../../docs/guide/monitoring.md) and stores both sides.

## Good to know

- **The middleware takes about 1 ms per request** (order lookup: 0.8 ms without it, 1.9 ms with it, one client, on a
  4-core cloud machine). To pay it on some routes only, put them in a [group](../../docs/guide/groups.md) and write
  `AFTER ALL GROUP <name>`.
- **Anyone can post timings**, as with every page statistic. The route only keeps those of requests this server
  answered, once each, so nobody can fill the table with made-up requests. The numbers themselves can be made up.
- `quackapi_requests()` remembers the last 10,000 requests. On a busy server raise `request_ring`, or timings arrive too
  late to find theirs.
- Only requests to the page's own server are seen. Browsers hide the timings of other origins unless those send
  `Timing-Allow-Origin`, and the script skips them.
- If your app sends a `Server-Timing` header of its own, add `request;desc="…"` to it instead of using the middleware.
- Rows stay until you delete them: `DELETE FROM browser_timings WHERE received_at < now() - INTERVAL 30 DAY`.
