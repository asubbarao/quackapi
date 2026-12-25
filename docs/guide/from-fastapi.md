# Moving over from a FastAPI app, one route at a time

You do not have to rewrite an app to use quackapi for part of it. Put quackapi in front, let it answer the routes you have
written in SQL, and let it hand every other request to the app that is already running:

```sql
CREATE ROUTE report GET '/reports/sales' AS SELECT 'march' AS month, 1200 AS sales;

CREATE MOUNT app AT '/' TO 'http://127.0.0.1:9000';

FROM quackapi_serve(8000);
```

```sh
uvicorn app:app --port 9000        # the app as it is
curl http://127.0.0.1:8000/reports/sales   # quackapi
curl http://127.0.0.1:8000/anything/else   # the app
```

Clients see one address. Move a route by creating it here, and move it back with `DROP ROUTE`. It is also the way to
keep the routes that need Python, such as a model or an SDK, next to the ones that are queries. The server behind a
mount can be written in anything that speaks HTTP.

## The statement

```sql
CREATE [OR REPLACE] MOUNT <name> AT '<path>' TO 'http://<host>[:<port>][/<path>]'
  [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scope> …'] [CORS '<origins>' | CORS 'none']
  [WITH (header = '<name>: <value>' [, …], forward_credential = true)];

DROP MOUNT <name>;
FROM quackapi_mounts();
```

`AT '/v1' TO 'http://127.0.0.1:9000/api'` sends `/v1/books?page=2` to `/api/books?page=2`, and `/v1` to `/api`. A redirect
of the app to a path below `/api` reaches the client as one below `/v1`.

- A route or stream of yours always wins. A mount gets what none of them answers, also another method of the same path.
  When several mounts fit, the longest path wins, and `//private/x` gets past none of them: it is a 404 when there is a
  mount at `/private`. `/health`, `/docs` and the other
  [built-in addresses](../reference/functions.md#built-in-http-paths-not-functions) stay quackapi's.
- Next to a [folder of files](static-files.md), the longer path wins too. On the same path, the folder answers for the
  files it has and the mount gets the rest.
- Requests and answers pass through unchanged and piece by piece, so uploads, downloads and event streams work.
  WebSockets do not.
- `REQUIRE` checks the sign-in here, and the [scopes, quotas and usage](api-keys.md) of an API key. The app then finds who it is in `X-Auth-Subject`, and can trust that header if only
  quackapi can reach it, because one that a client sends is removed.
- The key, token or password that `REQUIRE` checked is not sent on, because the app could use it here.
  `forward_credential = true` sends it. A sign-in of the app's own passes: with `REQUIRE keys`, where `keys` reads
  `X-API-Key`, the app still gets `Authorization`.
- `header = 'Authorization: Bearer …'` adds a header of your own to every request, in place of the client's. Repeat it
  for more. The values are treated as secrets: `quackapi_mounts()` shows only the names, and
  [`quackapi_save()`](after-a-restart.md#secrets) leaves them out.
- The app also gets `X-Request-ID`, `X-Forwarded-For`, `X-Forwarded-Proto`, `X-Forwarded-Host` and
  `X-Forwarded-Prefix`. Start uvicorn with `--proxy-headers`, which it needs behind any proxy.
- The app behind may ignore upper and lower case, so `/Private/x` is a 404 when a mount at `/private` has `REQUIRE` and
  a mount further up does not.
- `CORS`, `trusted_hosts`, `security_headers`, the request log and the request size limit hold for a mount too.
  [Middleware](../MIDDLEWARE.md) written in SQL and [row policies](policies.md) do not: the app reads its own data.
- When the app does not answer, the client gets a 502, and a 504 when it takes longer than `query_timeout_ms`.
- The address must be `http://`. For a server on another machine, use a private network.

## A good order

1. Run both, with one mount at `/`. Nothing changes for clients.
2. Move the routes that read and list data first. In SQL those are a few lines each.
3. [List the routes and models](../from-fastapi.md) of the old app with `quack_from_routes` and `quack_from_models`,
   and use [the table of equivalents](../fastapi-parity.md#where-to-find-what) for the rest.
   [A whole app and its port](../../examples/from-fastapi/README.md) shows what becomes of `Depends`, Pydantic models,
   exception handlers and the data, and what stays different.
4. Drop the mount when nothing reaches it: `FROM quackapi_requests()` shows what still does.
