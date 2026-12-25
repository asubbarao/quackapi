# Repeating a request safely: `IDEMPOTENT`

A client that loses the connection does not know whether its `POST` arrived. With `IDEMPOTENT` it can send the
request again with the same `Idempotency-Key`: the handler does not run again, and the client gets the first answer.

```sql
CREATE AUTH shop AS API_KEY;
FROM quackapi_add_api_key('shop', 'k-secret', 'alice');
CREATE TABLE orders (id UUID DEFAULT uuid(), item VARCHAR);

CREATE ROUTE add_order POST '/orders' STATUS 201 REQUIRE shop IDEMPOTENT
AS INSERT INTO orders (item) VALUES ($item) RETURNING id, item;
```

```sh
curl -X POST http://127.0.0.1:8000/orders -H 'X-API-Key: k-secret' -H 'Idempotency-Key: 8e03978e' \
  -H 'Content-Type: application/json' -d '{"item": "tea"}'
# 201 [{"id":"0b1c…","item":"tea"}]
# The same command again: the same 201 and the same id, with the header Idempotent-Replayed: true
```

| The request | The answer |
|---|---|
| Has no key | Runs as usual, or 400 with `required = true` |
| Has a new key | Runs, and the answer is kept |
| Has a known key, and the same path and body | The kept answer, with `Idempotent-Replayed: true` |
| Has a known key, but another path or body | 422 |
| Has the key of a request that is still running | 409 with `Retry-After` |
| Has the key of a request that failed | Runs again. A failed handler's writes are undone and its key is free |

**A key belongs to one caller.** Two callers can use the same key without seeing each other's answers, and so can one
subject in [two tenants](auth.md#one-database-per-tenant). That is why the route needs `REQUIRE`. For a public route,
`IDEMPOTENT (shared_keys = true)` allows it without: anyone who sends the same key and the same request then gets the
kept answer.

## Options

`IDEMPOTENT (header = 'Idempotency-Key', required = true, keep = '24h', shared_keys = true)`

| Option | Default | Meaning |
|---|---|---|
| `header` | `Idempotency-Key` | The header with the key, 1 to 255 characters |
| `required` | `false` | Refuse a request without a key |
| `keep` | `'24h'` | How long an answer is kept. After that the key counts as new |
| `shared_keys` | `false` | One set of keys for all callers |

It works on `POST`, `PUT`, `PATCH` and `DELETE`, and not together with `stream := true` or a route that runs its
caller's SQL.

## What is promised

- **The handler's writes and the kept answer are one transaction.** After a crash there are both or neither.
- **Except when the handler writes in another attached database**, such as Postgres, SQLite or a
  [tenant's own](auth.md#one-database-per-tenant). DuckDB cannot commit to two databases at once. If the process dies
  between the two commits, a repeat gets a 409 that says to check whether the change was made. The handler does not
  run again on a guess.
- **Calls to other services are not covered.** A handler that uses `quackapi_post`, `quackapi_enqueue` or
  `quackapi_send_webhook` and then fails has made that call, and makes it again on the next try. For messages, use
  [the insert that is part of your transaction](webhooks.md#in-the-same-transaction-as-your-data).
- The key is stored as a hash. The kept answer is stored as it was sent, in the table `quackapi_idempotency_keys`.
- With a database file, keys survive a restart. In memory, they do not.
- After a write conflict with another request, the handler
  [runs again](routes-and-params.md#when-requests-write-at-the-same-time) as on any other route: the conflict has undone
  its writes. If the answer is still 409 with `Retry-After`, send the same key again.

With [`ASYNC`](background-jobs.md), a repeated request gets the same job id, so one key makes one job. The job itself
can still run more than once.
