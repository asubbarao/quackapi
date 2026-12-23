# The admin page

`/quackapi/admin` shows what your servers are doing now, in a browser, and lets you stop a request.

![The admin page: busy workers, requests per second, running requests with a cancel button, and numbers per route](../images/admin-page.png)

There is no page until you say who the administrators are. Name a sign-in scheme, and what makes one of its callers an
administrator:

```sql
CREATE AUTH site AS API_KEY;
FROM quackapi_create_api_key('site', 'alice', scopes := ['admin']);

FROM quackapi_serve(8000, admin_auth := 'site', admin_claim := 'scope=admin');
```

Open `http://127.0.0.1:8000/quackapi/admin` and sign in with the `api_key` that the second statement shows. The page keeps
it in memory only, so a reload asks again. From other machines, use it over [HTTPS](https.md): the key is sent with every
request.

The page shows every caller's requests, so a key without that scope gets 403. Your customers can have keys of the same
scheme: only you give out scopes.

## Other ways to say who is an administrator

`admin_claim` is `'name=value'`. It works with [API keys](api-keys.md) and with [tokens](auth.md):

| `admin_claim` | Who gets in |
|---|---|
| `'scope=admin'` | Keys and tokens with that scope |
| `'sub=alice'` | Every key or token of `alice` |
| `'role=admin'` | Tokens with that claim |
| `'groups=admins'` | Tokens whose `groups` list has that value |

Choose a claim that callers cannot set for themselves.

If the scheme reads a [cookie](auth.md), as it does with `CREATE LOGIN`, sign in to your app first. The page then opens
without asking.

## What it shows

It refreshes every two seconds, and covers every server of the process:

- how many workers are busy, and with what
- requests per second and busy workers while the page has been open, up to five minutes
- the requests running now, with their SQL. **Cancel** stops the SQL, and the caller gets 503
- each route's requests, errors and speed in the last minute, sorted by the busiest, the slowest or the most errors
- the latest requests, the latest errors and the slowest ones. Open one to see
  [where its time went](monitoring.md#where-the-time-goes)
- how much waits in each [queue](queue.md)

The same numbers are in [SQL functions](../reference/functions.md#quackapi_active_requests), for your own dashboard.
The page's own requests are left out, but they are in the access log.

## When every worker is busy

Then the page has to wait for a worker too. Unless you set `worker_threads`, that takes 128 slow requests at once. To be
sure of getting in, give administrators a second server in the same process. It has its own workers and still sees the
first one:

```sql
FROM quackapi_serve(8000, host := '0.0.0.0');
FROM quackapi_serve(9000, admin_auth := 'site', admin_claim := 'scope=admin', worker_threads := 2);
```

The second one listens on `127.0.0.1` only, so the page is not on the network at all. It serves your routes too.

## How it is protected

- Without the right credential, the addresses behind the page answer 401 or 403 and show nothing. The page itself is only
  a sign-in form.
- Tokens and keys are checked again on every request.
- Cancelling works only from the page: a request that another site's page sends is refused, whatever `cors_origins` says.
- The page loads nothing from other sites, runs no script but its own, cannot be put in a frame, and shows paths, SQL and
  errors as plain text.
- Dropping the scheme closes the page at once.
