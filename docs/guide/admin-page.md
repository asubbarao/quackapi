# The admin page

`/quackapi/admin` shows what your servers are doing now, in a browser, and lets you stop a request.

![The admin page: busy workers, requests per second, running requests with a cancel button, and numbers per route](../images/admin-page.png)

There is no page until you say who the administrators are. Give them their own API keys, and name that scheme when you
start the server:

```sql
CREATE AUTH admins AS API_KEY;
FROM quackapi_add_api_key('admins', 'a-long-random-key', 'alice');

FROM quackapi_serve(8000, admin_auth := 'admins');
```

Open `http://127.0.0.1:8000/quackapi/admin` and sign in with the key. The page keeps it in memory only, so a reload asks
again. From other machines, use it over [HTTPS](https.md): the key is sent with every request.

Don't name a scheme that your API's own callers use. Every key of `admins` opens the page.

## Sign in with a token

A [JWT scheme](auth.md) proves who somebody is, not that they run the server, so it also needs `admin_claim`:

```sql
FROM quackapi_serve(8000, admin_auth := 'staff', admin_claim := 'role=admin');
```

Only tokens with that claim and value get in. A claim that is a list, such as `groups`, needs the value in the list. With
API keys, `admin_claim := 'sub=alice'` lets in only the keys added for `alice`.

If the scheme reads a [cookie](auth.md), as it does with `CREATE LOGIN`, sign in to your app first. The page then opens
without asking.

## What it shows

It refreshes every two seconds, and covers every server of the process:

- how many workers are busy, and with what
- requests per second and busy workers while the page has been open, up to five minutes
- the requests running now, with their SQL. **Cancel** stops the SQL, and the caller gets 503
- each route's requests, errors and speed in the last minute, sorted by the busiest, the slowest or the most errors
- the latest requests, the latest errors, and the slowest ones the server still remembers (`request_ring`)
- how much waits in each [queue](queue.md)

The same numbers are in [SQL functions](../reference/functions.md#quackapi_active_requests), for your own dashboard.
The page's own requests are left out, but they are in the access log.

## When every worker is busy

Then the page has to wait for a worker too. Unless you set `worker_threads`, that takes 128 slow requests at once. To be
sure of getting in, give administrators a second server in the same process. It has its own workers and still sees the
first one:

```sql
FROM quackapi_serve(8000, host := '0.0.0.0');
FROM quackapi_serve(9000, admin_auth := 'admins', worker_threads := 2);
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
