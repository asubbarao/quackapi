# Catch breaking changes before you ship them

Two checks, for two kinds of change:

- **You are about to change a table.** `quackapi_check()` plans every route against the changed tables and names the ones that break. Nothing runs.
- **You are about to change a route.** `quackapi_record()` keeps real requests and their answers. `quackapi_replay()` sends them to the new code and lists the answers that differ.

The examples use this API:

```sql
CREATE TABLE items (id INTEGER PRIMARY KEY, name VARCHAR, price INTEGER);
INSERT INTO items VALUES (1, 'duck', 5), (2, 'pond', 50);

CREATE ROUTE items GET '/items' AS SELECT id, name FROM items ORDER BY id;
CREATE ROUTE item GET '/items/:id' AS SELECT id, name, price FROM items WHERE id = $id::INTEGER;
CREATE ROUTE add_item POST '/items' STATUS 201 AS
  INSERT INTO items VALUES ($id, $name, $price) RETURNING id, name;
```

## Try a schema change

Make the change in a transaction, check, and roll back:

```sql
BEGIN;
ALTER TABLE items RENAME COLUMN price TO price_cents;
SELECT name, status, detail FROM quackapi_check() WHERE status <> 'ok';
-- item | broken | Binder Error: Referenced column "price" not found in FROM clause! …
ROLLBACK;
```

`add_item` still works, because its `INSERT` names no columns. A change of type breaks nothing here, but the answers are different:

```sql
BEGIN;
ALTER TABLE items ALTER price TYPE DECIMAL(10, 2);
SELECT name, status, detail FROM quackapi_check() WHERE status <> 'ok';
-- item     | changed | column price is DECIMAL(10,2), was INTEGER
-- add_item | changed | parameter price is DECIMAL(10,2), was INTEGER
ROLLBACK;
```

| Status | Meaning |
|--------|---------|
| `ok` | DuckDB can plan it, and it takes and answers the same columns as before the transaction |
| `changed` | It works, but a column or parameter has another name or type, or is new or gone |
| `broken` | Every request to it would fail. `detail` says why |
| `unknown` | It depends on the request, for example a route that runs the SQL it is sent, or `BODY ARROW` without declared columns |

Outside a transaction there is no "before", so only `ok`, `broken` and `unknown` appear. The check covers event streams, WebSockets, middleware, error handlers, the query of a `BASIC` sign-in, the `ALLOW` of a login and GraphQL tables too. A route whose [`RETURNS`](response-formats.md#promise-the-columns-of-an-answer) no longer holds is `broken`. It applies row policies the way a request does.

It finds what DuckDB can know without running the query. A cast that fails on some rows, or a filter that now matches nothing, needs a replay.

### Ship the change

`CREATE ROUTE` checks its SQL against the committed tables, so a renamed column and the route that reads it cannot go live in one step. Go in three, and every request is answered throughout:

```sql
ALTER TABLE items ADD COLUMN price_cents INTEGER;                          -- 1. add the new column
UPDATE items SET price_cents = price * 100;
CREATE OR REPLACE ROUTE item GET '/items/:id' AS                           -- 2. move the routes
  SELECT id, name, price_cents FROM items WHERE id = $id::INTEGER;
CREATE OR REPLACE ROUTE add_item POST '/items' STATUS 201 AS
  INSERT INTO items (id, name, price_cents) VALUES ($id, $name, $price_cents) RETURNING id, name;
ALTER TABLE items DROP COLUMN price;                                       -- 3. remove the old column
```

`CREATE`, `ALTER` and `DROP` statements of quackapi hold for every request at once, also inside a transaction. `ROLLBACK` takes them back. While the transaction is open, such statements on other connections are refused, so keep it short. Do not try out the `DROP` of a [policy](policies.md) or a login on a live server: the data is open until the `ROLLBACK`.

### Try several changes

Put the changes in a table and let one query try them. Each one runs in its own transaction, after the one before it is finished, and is never committed:

```sql
CREATE TABLE migrations AS FROM (VALUES
  (1, 'ALTER TABLE items RENAME COLUMN price TO price_cents'),
  (2, 'ALTER TABLE items ALTER price TYPE DECIMAL(10, 2)'),
  (3, 'ALTER TABLE items ADD COLUMN stock INTEGER')) t(id, change);

WITH RECURSIVE tried AS (
  SELECT 0 AS id, '[]' AS answer
  UNION ALL
  SELECT id, quackapi_selfdispatch(
    'BEGIN; ' || change || $$; SELECT name, status, detail FROM quackapi_check() WHERE status <> 'ok'$$).body
  FROM (SELECT m.id, m.change FROM tried JOIN migrations m ON m.id = tried.id + 1)
)
SELECT id, answer FROM tried JOIN migrations USING (id) ORDER BY id;
-- 1 | [{"name":"item","status":"broken", …}]
-- 2 | [{"name":"item","status":"changed", …}, …]
-- 3 | [{"name":"add_item","status":"broken", …}]
```

`quackapi_selfdispatch` is refused in a database with row policies. Check one change at a time there, as above.

## Who uses this column?

```sql
SELECT name, access FROM quackapi_route_dependencies()
WHERE object_name = 'items' AND column_name = 'price';
-- item     | read
-- add_item | write
```

`quackapi_route_dependencies()` lists every table, view, macro and outside function that a route uses, and the columns it reads or writes. A row without a `column_name` stands for the whole object, as in a `DELETE`. Views and macros are followed to the tables behind them.

## Record real requests

Recording is off until you turn it on, for the whole server or for some routes:

```sql
FROM quackapi_record(routes := ['item', 'items', 'add_item']);
-- … people use the API …
FROM quackapi_record_stop();

CREATE TABLE traffic AS FROM quackapi_recorded();   -- or COPY it to a file
```

The recording is in memory. It is gone when the process ends or when you start another one, so save it as above. Only a file or table that you make puts it on disk.

| Option | Default | |
|--------|---------|--|
| `routes` | every route | Names of the routes to record |
| `secrets` | none | More names to treat as secret, such as `['member_number']` |
| `max_bytes` | 64 MiB | Memory for the whole recording. When it is full, the oldest requests go first |
| `max_body_bytes` | 64 KiB | A request with a larger body is not recorded. Of a larger answer only the hash is kept, which still shows that it changed |

`FROM quackapi_record_status()` says how much is recorded, how many requests were `dropped` to make room and how many were `skipped`.

### What is left out

Secrets are replaced by `[left out]` before anything is stored, and `left_out` lists what was replaced:

- The `Authorization`, `Cookie` and API key headers. Of the headers, only `Accept`, `Content-Type` and those that the route declares as parameters are kept at all.
- Values under a name that says password, secret, token, API key, credential, session, signature, PIN or similar, in the query, the path, JSON and form bodies, and answers. In the query, also that of a redirect, `key` and `code` too.
- JSON Web Tokens, `Bearer …` values and addresses with a password in them, under any name.
- Any copy of such a value elsewhere in the same request or answer, such as in an error message.

Of an answer that is not JSON and mentions a secret, or that has more than 100 different ones, only the status is kept.

These are not recorded at all: refused sign-ins (401), rate limited requests (429), event streams, routes that run the SQL they are sent, and bodies that are neither JSON nor a form.

> **Personal data stays in.** Names, email addresses and whatever else your API answers with are recorded, and so are the claims of the signed-in user. A secret under an ordinary name is not recognised: add it to `secrets`. Treat a recording like a copy of the data.

## Replay them against new code

```sql
CREATE OR REPLACE ROUTE item GET '/items/:id' AS
  SELECT id, name, price / 100 AS price FROM items WHERE id = $id::INTEGER;

SELECT id, route, outcome, detail FROM quackapi_replay('traffic');
-- 1 | item     | changed | $[0].price is 0.05, was 5
-- 2 | add_item | skipped | writes: use writes := true to run it on a copy of the database
-- 3 | items    | same    | NULL
```

The source is a table, a view or a file such as `'traffic.parquet'`. Without one, the recording in memory is replayed.

| Outcome | Meaning |
|---------|---------|
| `same` | Same status, content type and answer |
| `changed` | `detail` lists the first differences |
| `reordered` | The same rows in another order. Add an `ORDER BY` if the order matters |
| `unstable` | It answers differently each time, for example with the current time. Leave such fields out with `ignore := ['generated_at']` |
| `skipped` | Not sent, for the reason in `detail` |
| `broken` | The route cannot be planned any more, as in `quackapi_check()` |

In CI, fail the build on what you did not expect:

```sql
SELECT CASE WHEN count(*) > 0 THEN error(count(*) || ' answers changed') END
FROM quackapi_replay('traffic.parquet') WHERE outcome IN ('changed', 'broken');
```

### What AI agents asked

If your routes are [tools for AI assistants](mcp-tools.md), the assistants' own transcripts are a recording too.
[`examples/agent-replay`](../../examples/agent-replay/README.md) sends the past calls to the new routes and lists those
that break. It also finds what a replay of HTTP requests cannot: a tool that is gone, or an argument with a new name.

### The data has to match

A replay compares answers, so it also reports rows that changed since the recording. Record together with a copy of the database, and replay on that copy:

```sql
ATTACH 'before.db';
COPY FROM DATABASE app TO before;
DETACH before;
FROM quackapi_record();
```

### Replay is safe by default

- **Only reads run.** What counts is what the route does now, as DuckDB plans it, not its method. A `GET` that inserts, or a `SELECT` that calls `nextval`, is skipped.
- **Functions from other extensions are not trusted**, because DuckDB cannot say whether they only read. Name the ones that do in `trust_functions := ['st_area']`. Quackapi's own functions that send requests or run SQL need this too.
- **`writes := true` runs writes on a copy.** The default database is copied into memory, the requests run there in the order they came, and the copy is dropped. It needs memory for the whole database. A route that writes to another database or to a file, changes a setting, or names your database in its SQL (`app.main.items`) is still skipped.
- **Middleware counts.** A route behind middleware that writes is treated as a route that writes.
- **Sign-ins are taken from the recording.** The recorded claims are used, so row policies apply as they did, and no token is needed. Rate limits, the request log and recording are off for replayed requests.
- **A request whose secret was needed is skipped**, for example a login with its password left out.

A trusted function runs for real, also with `writes := true`. Do not trust one that writes or sends something.

`quackapi_replay()` can be called by anyone who can run SQL on the server, and so can `quackapi_recorded()`. Do not offer either through a public route.
