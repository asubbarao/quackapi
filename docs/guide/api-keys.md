# API keys: issue, limit, rotate, revoke

Give each client its own key, decide what it may do and for how long, and see what it uses. Everything here is SQL:
quackapi keeps the keys, and `quackapi_api_keys()` and `quackapi_api_key_usage()` are tables you can query.

New to `CREATE AUTH` and `REQUIRE`? Read [Auth](auth.md) first.

```sql
CREATE AUTH site AS API_KEY;

CREATE ROUTE list_orders GET '/orders' REQUIRE site SCOPE 'orders:read' AS
SELECT * FROM orders WHERE customer = $claims_sub;

FROM quackapi_create_api_key('site', 'alice', scopes := ['orders:read'], expires_in := INTERVAL 90 DAY);
```

| key_id | api_key | subject | scopes | expires_at |
|---|---|---|---|---|
| `qk_3fTz…` | `qk_3fTz…_8Kd…` | alice | ['orders:read'] | 2027-03-23 … |

**`api_key` is shown this once.** quackapi keeps only its SHA-256 hash, so nobody can look the key up later, and a
copy of the database does not contain it. The client sends it as `X-API-Key: qk_…` or `Authorization: Bearer qk_…`.
`key_id`, the start of the key, is not secret. Use it to talk about a key, or to find which one leaked.

## Settings of a key

All are optional, and come after the scheme and the subject.

| Argument | Meaning |
|---|---|
| `name := 'laptop'` | A label for the listing |
| `scopes := ['orders:read']` | What the key may do. Without it, a key opens no route that has a `SCOPE` |
| `expires_in := INTERVAL 90 DAY` | How long it works. Or `expires_at := TIMESTAMPTZ '…'` |
| `quota := 1000, quota_per := 'day'` | Requests per `'day'` or `'month'`, by the calendar in UTC |

The arguments can come from a table, one key per row:

```sql
CREATE TEMP TABLE new_keys AS
SELECT email, api_key
FROM customers, quackapi_create_api_key('site', email, quota := plan_quota, quota_per := 'month');
```

Two rows with exactly the same arguments share one key.

To bring keys that clients already have, `quackapi_add_api_key(scheme, key, subject)` takes the same settings. Adding
a key again replaces its settings. Use long random keys: a short one can be guessed, also from its hash.

## Scopes

`SCOPE` on a route names what a key must be allowed to do. With several, separated by spaces, it must have them all.

```sql
CREATE ROUTE add_order POST '/orders' REQUIRE site SCOPE 'orders:write' AS
INSERT INTO orders VALUES ($id, $claims_sub) RETURNING id;
```

- No key, or one that does not work: **401**. A good key without the scope: **403**, `Not enough permissions`, and a
  `WWW-Authenticate` header with the scopes it needs. FastAPI's security scopes answer the same.
- A scope is only a name. `orders:write` does not include `orders:read`, and there are no wildcards.
- Routes in a [group](groups.md) with a `SCOPE` need the group's scopes and their own. A route that names another
  scheme with `REQUIRE` leaves the group's scopes behind.
- `SCOPE` also works on [streams](stream.md), GraphQL mounts, and
  [a table's API](table-api.md), which can have one `READ SCOPE` and one `WRITE SCOPE`.
- Tokens work the same. For [JWT schemes](auth.md#jwt-hs256) the scopes come from the claims `scope`, `scp` and
  `permissions`, which covers Auth0, Okta and Microsoft.
- In a handler, `$claims_scope` has the scopes and `$claims_key_id` the key.

## Rotate

A client gets a new key with the same subject, scopes, quota and lifetime, and the old one stops:

```sql
FROM quackapi_rotate_api_key('qk_3fTz…', grace := INTERVAL 1 DAY);
```

With `grace` both keys work for that time, so the client can switch without an outage. Without it the old key stops at
once. Both draw on the same quota, so rotating does not reset it.

## Revoke

```sql
SELECT quackapi_revoke_api_key('qk_3fTz…');
-- true; false when there is no such key or it was revoked before
```

The next request with that key gets a 401, and event streams and WebSockets that it opened are closed. It is for good:
a revoked key cannot be added again. Revoking several is a query:

```sql
SELECT quackapi_revoke_api_key(key_id) FROM quackapi_api_keys() WHERE subject = 'alice';
```

## See the keys and what they use

```sql
SELECT key_id, subject, status, quota_used, quota, last_used_at FROM quackapi_api_keys();

SELECT day, route, sum(requests) AS requests, sum(refused) AS refused
FROM quackapi_api_key_usage()
GROUP BY ALL ORDER BY ALL;
```

`refused` counts requests with a good key that were turned away because of a missing scope or a full quota. Over the
quota the answer is **429** with a `Retry-After` header. Those requests do not count as used.

Requests are counted in memory, which adds about nothing to a request. Usage is kept for 92 days. To keep it longer,
copy finished days to a table of your own:

```sql
INSERT INTO usage_history
FROM quackapi_api_key_usage() WHERE day = (now() AT TIME ZONE 'UTC')::DATE - 1;
```

## Let clients manage their own keys

These are ordinary functions, so routes can call them. Check whose key it is:

```sql
CREATE ROUTE my_keys GET '/keys' REQUIRE session AS
SELECT key_id, name, status, created_at, last_used_at FROM quackapi_api_keys() WHERE subject = $claims_sub;

CREATE ROUTE new_key POST '/keys' REQUIRE session AS
SELECT key_id, api_key FROM quackapi_create_api_key('site', $claims_sub, name := $name);

CREATE ROUTE revoke_key DELETE '/keys/:id' REQUIRE session AS
SELECT quackapi_revoke_api_key(key_id) AS revoked
FROM quackapi_api_keys() WHERE key_id = $id AND subject = $claims_sub;
```

Here `session` is how a person signs in, for example [with Google](auth.md#signing-in-from-a-browser).

## After a restart

Keys live in memory, like routes. After [`FROM quackapi_save()`](after-a-restart.md) they are kept in the database file
as hashes, with revoked ones, and so is their usage: a monthly quota does not start again with the server. Usage is
written every few seconds and when the server stops, so a crash can lose the last few seconds of it.

If a script creates your routes at every start, [restore only the keys](after-a-restart.md#when-your-api-is-in-a-script).
