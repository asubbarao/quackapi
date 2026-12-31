# Reload when the file changes

Quackapi can watch the SQL file that holds your API. Save the file, and the running server has the new API, like
`fastapi dev`. No connection is dropped. If the file has a mistake, the API from before goes on answering.

End your `app.sql` with this line:

```sql
FROM quackapi_serve(8000, reload := 'app.sql', block := true);
```

Start it as always:

```sh
duckdb app.duckdb -f app.sql
```

Now change a route in `app.sql` and save. Within a second or so the server prints what it did:

```text
quackapi: loaded app.sql: 1 created, 1 replaced
```

With a mistake in the file it prints where, once:

```text
quackapi: app.sql:14: Invalid handler SQL for route "orders": Binder Error: Referenced column "nme" not found in FROM clause! …
quackapi: the API stays as it was
```

## What a reload runs

**A reload only defines things. It never runs a statement that changes data.**

| In the file | What a reload does |
|---|---|
| `CREATE` of a route, stream, group, auth, middleware, policy, lane, queue or anything else of Quackapi | Creates it, or replaces the one the file made before. `OR REPLACE` is not needed |
| `CREATE MACRO`, `CREATE VIEW` | The same |
| `ALTER TABLE … ADD ROW ACCESS POLICY`, `SET MASKING POLICY` | The same |
| One of these that you removed from the file | Drops it |
| `CREATE TABLE`, `CREATE SEQUENCE`, `CREATE TYPE`, `CREATE INDEX` and `CREATE SCHEMA` | Creates it if it is missing. One that exists stays as it is, with its rows |
| `INSERT`, `UPDATE`, `DELETE`, `ALTER TABLE`, `DROP`, `COPY`, `CALL`, `SELECT` | Nothing. A new one is named with its line, so that you can run it yourself |
| `LOAD`, `INSTALL`, `ATTACH`, `SET` | Runs it if it is new. `SET threads` needs a restart |
| `quackapi_serve` and commands of the shell, such as `.mode` | Nothing. `.read` is followed, and the files it reads are watched too |

What did not change in the file is left alone. Its open event streams, rate limits and [statistics](monitoring.md) stay,
and so do its [cached answers](cache.md) when only other routes changed.

Definitions that you made by hand, or that came from another file, are not touched.

To change a table, run the `ALTER TABLE` yourself, in the shell or through
[a route for operators](operating.md), and change the `CREATE TABLE` in the file to match.

## All or nothing

The whole file is loaded in one transaction. It takes effect at once, when everything in it worked:

- A request that is running keeps the API it started with. The next one has the new API. None gets half of each.
- If a statement fails, nothing changes.
- If a route outside of the file, or one further down in it, would stop working, nothing changes either, and the
  message names it. [`quackapi_check()`](catch-breaking-changes.md) finds these.

When a macro or view changes, new requests wait until the running ones have finished, for one second at most. A query
that runs longer than that may see the new macro.

A request that has not come to its query by then, such as a slow upload, is not answered with a mix of both. If a policy
or view that it needs has changed, the client gets a 503 and can send it again.

Event streams and WebSockets that are open end when their own definition or their auth changes, and the client connects
again. That goes for a WebSocket through a [mount](from-fastapi.md#websockets) as well.

`LOAD`, `INSTALL`, `ATTACH` and `SET` run before the transaction, so they stay when a later statement fails.

## More than one file

`reload` takes a pattern or a list. The files are loaded together, in the order of their names or of the list:

```sql
FROM quackapi_serve(8000, reload := 'api/*.sql', block := true);
-- or
FROM quackapi_serve(8000, reload := ['tables.sql', 'routes.sql'], block := true);
```

A new file that fits the pattern is found as well. Paths start at the folder that DuckDB was started in.

## Is it up to date?

```sql
SELECT file, watched, loaded_at, error, error_line FROM quackapi_reloads();
```

`error` is empty when the last load worked. Otherwise the API is the one from before, also when the disk was full or
another connection was in the way.

## Deploy without a restart

`quackapi_load` loads a file once. It is as careful under load as the watcher, so a production server can use it:
copy the new file to the server, then call it from the shell or from a route.

```sql
CREATE AUTH deployer AS API_KEY;

CREATE ROUTE deploy POST '/deploy' REQUIRE deployer AS
SELECT action, kind, name, detail FROM quackapi_load('app.sql');
```

```sh
curl -X POST -H "X-API-Key: $DEPLOY_KEY" http://127.0.0.1:8000/deploy
# [{"action":"replaced","kind":"route","name":"orders","detail":null}]
```

The answer has a row for each thing that changed. `action` is `created`, `replaced`, `dropped`, `skipped` for a
statement that was not run, or `broken` for a route that did not work before either. If the load fails, the client gets
a 500 without the reason, which is in `quackapi_reloads()` and on stderr.

Whoever writes the file decides what your server does. Write its path into the route, and never take it from the
request.

In production leave out `reload` and use `quackapi_load`, so that a half-finished copy is never picked up.

## Good to know

- `quackapi_load` does not work after `BEGIN`, because it has a transaction of its own.
- [Hooks](hooks.md) that run `ON START` do not run again after a reload.
- A [lane](self-dispatch.md#lanes-how-much-at-once) that changes keeps what runs and waits in it. One that a queue
  outside the file uses is not dropped.
- An auth that has API keys is not dropped by a reload, because its keys would be lost. Run `DROP AUTH` yourself.
- In [Docker](docker.md), mount the folder with your file and not the file alone. Many editors save by putting a new
  file in place of the old one, and a container goes on seeing the old one.
- `duckdb app.duckdb -c "FROM quackapi_serve(8000, reload := 'app.sql', block := true)"` also starts a file that has no
  `quackapi_serve` in it. The rule above holds from the start then, so its `INSERT`s do not run.
- The browser does not refresh by itself.
