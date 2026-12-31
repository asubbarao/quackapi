# Self-dispatch: SQL that runs SQL

`quackapi_selfdispatch(sql)` runs SQL text on this database and returns a receipt. The text is a value, so a query can
write it: one statement per row, for as many rows as you have. A statement can be anything that DuckDB runs: a call to
another server, a shell command, a file, DDL, a `PRAGMA`.

This page is about running many things at once and in the right order. What a receipt holds and which limits apply is in
[Running SQL sent by the caller](sql-over-http.md#quackapi_selfdispatchsql-the-exec-route-without-http).

The examples run from top to bottom. They call two small servers, which are routes of the same database:

```sql
CREATE ROUTE prices GET '/prices/:id' PARAM id INTEGER RATE LIMIT 5 PER 1 AS SELECT $id AS id, $id * 10 AS price;
CREATE ROUTE stock  GET '/stock/:id'  PARAM id INTEGER RATE LIMIT 2 PER 1 AS SELECT $id AS id, $id % 3 AS in_stock;
FROM quackapi_serve(8000);
CREATE TABLE items AS SELECT unnest(range(1, 7))::INTEGER AS id;
```

## One statement per row

```sql
WITH receipts AS (
  SELECT array_agg(quackapi_selfdispatch('SELECT $id * 2 AS twice', params := {id: id})) AS all_of_them
  FROM items
)
SELECT r.status, r.rows[1].twice AS twice, r.error
FROM receipts CROSS JOIN UNNEST(all_of_them) AS t(r);
```

- **`params`** gives each `$name` its value. The value never becomes SQL text, so it needs no quoting.
- **Collect the receipts with `array_agg`, then unnest them.** `unnest(quackapi_selfdispatch(…))` runs the SQL once for
  every field.
- **Failed statements give a receipt too**: `status` is 400 or more and `error` says why. Keep those rows.
- `started_at`, `elapsed_ms` and `attempts` say when it ran, for how long, and how often it was sent.
- `timeout_ms := 5000` limits this statement, also beyond the session's `quackapi_query_timeout_ms`.

## Lanes: how much at once

A lane is a named limit. Everything that names it shares it: self-dispatch,
[calls to other servers](call-other-services.md#keep-to-the-other-services-limits), [programs](run-programs.md) and
[queues](#a-queue-that-fires-ten-at-a-time), from all connections of the process.

```sql
CREATE LANE prices WITH (rate = '5/1s', retry_refused = 5);
CREATE LANE stock  WITH (rate = '2/1s', at_once = 2, retry_refused = 5);
```

| Option | Meaning |
|--------|---------|
| `rate` | At most this many starts in any such time: `'10/1s'`, `'100/1m'` |
| `at_once` | At most this many running |
| `retry_refused` | When a server answers 429, or 503 with `Retry-After`, the whole lane waits as long as it asks and the call is sent again, up to this many times (default 3). `retries := n` in a call takes the place of this number |

At least `rate` or `at_once` is needed. `FROM quackapi_lanes()` shows what runs and waits. `DROP LANE prices` removes it.

### Two servers with different limits

Order the rows as you want them sent. Each goes as soon as its own lane is free, so the slow server never holds up the
fast one:

```sql
WITH calls AS (
  SELECT id, 'prices' AS server FROM items
  UNION ALL
  SELECT id, 'stock' AS server FROM items
),
receipts AS (
  SELECT array_agg({server: server, id: id, r: quackapi_get(
           'http://127.0.0.1:8000/' || server || '/' || id, lane := server
         )} ORDER BY id, server) AS all_of_them
  FROM calls
)
SELECT c.server, c.id, c.r.status, c.r.attempts, c.r.body
FROM receipts CROSS JOIN UNNEST(all_of_them) AS t(c);
```

A lane also makes waiting cheap. Without one, about as many statements overlap as DuckDB has threads. With one, up to
`async_threads` do (four times the cores, `SET async_threads = 64` for more). Put work that mostly waits, such as HTTP
calls and shell commands, in a lane.

### What runs inside a lane

A statement that has its turn shares it with everything it calls. Naming the same lane again inside does not wait twice.
It also hears of refusals of the calls inside that name no lane.
Two statements that hold different lanes and each ask for the other's wait until one reaches its time limit, so always
nest lanes in the same order.

## Several steps in order

A list runs on one connection, one statement after another. A temporary table, a setting or an `ATTACH` of one statement
is there for the next, and every statement has its own receipt:

```sql
CREATE LANE files WITH (at_once = 1);

WITH steps AS (
  SELECT quackapi_selfdispatch([
    'SET VARIABLE cheap = 30',
    'CREATE TEMP TABLE got AS SELECT unnest(range(1, 7)) * 10 AS price',
    'COPY (FROM got WHERE price <= getvariable(''cheap'')) TO ''cheap.csv''',
    'CREATE OR REPLACE TABLE cheap AS FROM ''cheap.csv''',
    'ALTER TABLE cheap ADD COLUMN IF NOT EXISTS note VARCHAR'
  ], lane := [NULL, NULL, 'files', 'files', NULL]) AS receipts
)
SELECT r.status, r.error, r.elapsed_ms
FROM steps CROSS JOIN UNNEST(receipts) AS t(r);
```

- After a statement that fails, the others are not run and have status 424. `keep_going := true` runs them anyway.
- `lane` is one name for all, or a list with a name or `NULL` for each. `params` can be a list in the same way.
- With the `shellfs` extension, a step can be a command: `'FROM read_csv(''make build 2>&1 |'')'`.

## Try it without keeping it

`rollback := true` runs everything, gives you the receipts and undoes the changes:

```sql
SELECT quackapi_selfdispatch([
         'DELETE FROM items WHERE id > $keep',
         'SELECT list(id ORDER BY id) AS would_stay FROM items'
       ], params := {keep: 2}, rollback := true)[2].rows[1].would_stay;
```

It undoes what the statement changed in this database. HTTP calls, files, shell commands, `SET GLOBAL` and dispatches
inside it (which have their own connection) stay done.

## A plan you can stop and resume

Keep the statements in a table and write each receipt beside it. Run the same query again after a stop or an error: it
takes only what has not succeeded.

```sql
CREATE TABLE stock_now (id INTEGER, in_stock INTEGER);
CREATE TABLE plan AS
SELECT id, 'INSERT INTO stock_now SELECT unnest(body::JSON::STRUCT(id INTEGER, in_stock INTEGER)[], max_depth := 2) '
           || 'FROM quackapi_get(''http://127.0.0.1:8000/stock/' || id || ''')' AS sql,
       NULL::INTEGER AS status, NULL::VARCHAR AS error
FROM items;

CREATE OR REPLACE TEMP TABLE ran AS
WITH receipts AS (
  SELECT array_agg({id: id, r: quackapi_selfdispatch(sql, lane := 'stock')}) AS all_of_them
  FROM plan
  WHERE status IS NULL OR status >= 400
)
SELECT c.id, c.r.status, c.r.error
FROM receipts CROSS JOIN UNNEST(all_of_them) AS t(c);

UPDATE plan SET status = ran.status, error = ran.error FROM ran WHERE ran.id = plan.id;
```

A whole receipt cannot be a column of a table, because `columns` holds types. Keep the fields you need, or `r::JSON`.

## A queue that fires ten at a time

A queue `WITH (run = 'sql')` runs its payloads as SQL while a server is up. Nothing has to claim or finish the jobs. Load
it as full as you like:

```sql
CREATE QUEUE gun WITH (run = 'sql', at_once = 10, lane = 'prices');
CREATE TABLE shots (id INTEGER, price INTEGER);

WITH loaded AS (
  SELECT quackapi_enqueue('gun',
    'INSERT INTO shots SELECT unnest(body::JSON::STRUCT(id INTEGER, price INTEGER)[], max_depth := 2) '
    || 'FROM quackapi_get(''http://127.0.0.1:8000/prices/' || id || ''')') AS job
  FROM items
)
SELECT array_agg(job) AS jobs FROM loaded;
```

Each run is a row, with its answer or its error:

```sql
SELECT job_id, attempt, elapsed_ms, status, error FROM quackapi_queue_runs('gun');
```

Retries, `key` for jobs that must follow each other, and `run_at` for later are in
[Job queues](queue.md#queues-that-run-sql). To load the queue on a schedule, put the `quackapi_enqueue` query in
[`cron`](scheduled-routes.md).

## What to know

- **Another connection.** A dispatch does not see your open transaction, temporary tables, variables or `USE`.
- **`BEGIN` without `COMMIT`** changes nothing: the connection ends with the statement.
- **Use the receipts.** DuckDB may skip a dispatch in a CTE that nobody reads. `array_agg` and `UNNEST` read all.
- **Nested dispatches** without a lane run one after another.
- **The number of threads** (`SET threads` and its relatives) cannot be changed from inside a dispatch.
- **Lanes belong to the running process.** Two processes that call the same server each have their own limit.
  [`quackapi_save()`](after-a-restart.md) keeps their definitions.
