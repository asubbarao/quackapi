# Cached answers

`CACHE` keeps a route's answer in memory and gives it to the next request that asks for the same thing. The query does
not run again until its data changes.

```sql
CREATE TABLE sales AS SELECT i % 5 AS shop, i AS amount FROM range(1000000) t(i);

CREATE ROUTE totals GET '/totals' CACHE AS
SELECT shop, sum(amount) AS total FROM sales WHERE shop >= $from::INTEGER GROUP BY shop ORDER BY shop;
```

```sh
curl -i 'http://127.0.0.1:8000/totals?from=3'
# HTTP/1.1 200 OK
# ETag: W/"0d1f…"
# Cache-Control: no-cache
# X-Cache: MISS
```

The second request says `X-Cache: HIT` and has an `Age` in seconds. `BYPASS` means that this request could not use the
cache.

## When an answer is dropped

| Clause | The answer is kept |
|--------|--------------------|
| `CACHE` | until anything commits to a database that the query reads |
| `CACHE TTL '30s'` | for 30 seconds after it was made, whatever happens to the data |

With plain `CACHE`, a request that starts after a write has finished never sees the data from before it. That holds for
writes from routes, from your own session and from any other connection in the same process.

Changes are noticed per database, not per table. A route that writes to `orders` also drops the cached answers about
`products` when both are in one file, and so does middleware that writes a log row for each request. If that happens too
often, use a TTL, or keep the busy table in a database of its own (`ATTACH 'log.db'`). The table of `access_log` and
the saved use of API keys are the exception: their rows drop nothing else. A macro counts as reading the database that it
is defined in.

`CREATE ROUTE` refuses plain `CACHE` when a change could go unnoticed, and says why. That is the case for `now()`,
`random()` and similar functions, for files, for Postgres and other attached systems, and for functions like
`quackapi_get`, and for a `$$` handler of several statements. Those routes need a TTL. `SET GLOBAL` is not noticed
either; run `FROM quackapi_clear_cache();` after it.

A handler that writes cannot be cached at all, because an answer from the cache would skip the write. That includes a
write inside a `WITH`.

## Who gets which answer

- Sign-in, [scopes and quotas](api-keys.md), rate limits and `BEFORE` middleware come first, on every request. Only then is the cache asked.
- The parameters are part of what is looked up, and so is every `$claims_…` that the handler uses. A handler that
  selects by `$claims_sub` has one answer per person.
- Under a [row or masking policy](policies.md) the caller's claims are part of the query itself, so nobody gets another
  person's rows. Such an answer is also dropped when its data changes, even with a TTL, so access that you take away is
  gone at once.
- With [a database per tenant](auth.md#one-database-per-tenant), each tenant has its own answers.
- Middleware that sets a variable or creates something for the handler switches the cache off for its routes.
- An answer with `set_cookie`, and every error, is not kept.

## What the browser does

Each answer has an `ETag`. A client that sends it back in `If-None-Match` gets a short `304 Not Modified` when nothing
changed. Browsers do this by themselves. `Cache-Control` is `no-cache`, which lets a browser keep the answer as long as
it asks each time, and `private, no-cache` behind a sign-in. Return your own in
[`response_headers`](headers-cookies-redirects.md) to change that.

Without `CACHE`, a handler can return an `ETag` in `response_headers` itself and gets the same `304`.

## Look inside

```sql
SELECT route, hits, bytes, expires_in_ms FROM quackapi_cache();
FROM quackapi_clear_cache();          -- all of it
FROM quackapi_clear_cache('totals');  -- one route
SET GLOBAL quackapi_cache_max_bytes = 268435456;  -- 256 MiB; the default is 64 MiB and 0 switches it off
```

When the memory is full, the answer that went unused the longest goes first. When many requests miss the same answer at
once, one of them runs the query and the others wait for it.

`CACHE` is for `GET` and `HEAD` routes, and not for `stream := true`.
