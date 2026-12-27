# Routes over PostgreSQL

```sql
INSTALL postgres;
LOAD postgres;
ATTACH 'host=127.0.0.1 dbname=mydb' AS pg (TYPE postgres);
CREATE ROUTE orders GET '/orders/:id' AS
  SELECT * FROM pg.public.orders WHERE id = $id::BIGINT;
```

Configure credentials using DuckDB secrets or PostgreSQL environment variables.
The former quackapi `pg_dsn` option and `quackapi_pg_dsn` setting are retired:
nonempty values now fail explicitly. Attach the database with the PostgreSQL
extension and use the attached catalog in route SQL. PostgreSQL-specific SQL can
also use the extension's `postgres_query` and `postgres_execute` functions.

## The fastest way to write a route

The fastest Postgres route is a single `postgres_query` call. DuckDB has nothing
to plan in it, so a repeat request goes straight to Postgres, which also does the
filtering, ordering and limiting:

```sql
CREATE ROUTE order_fast GET '/orders-fast/:id' AS
  SELECT * FROM postgres_query('pg', 'SELECT * FROM orders WHERE id = $1',
                               params := row($id::BIGINT));
```

The select list may also name, cast and rename the statement's columns, as in
`SELECT id::BIGINT AS id, name`, or take them by pattern, as in
`SELECT COLUMNS('^n')::BIGINT, COLUMNS('^t')`. Anything more, such as a `WHERE`
or an expression, sends the handler through DuckDB's planner on every request.

Once a table has a [row policy](policies.md#what-a-route-may-do-once-a-policy-exists), the SQL must be written in the
route, as here, and no policy may be on a Postgres table: an attached table, `FROM pg.orders`, then does it.

It runs inside `BEGIN … COMMIT` like any other handler. Add
`use_transaction := false` to let the one statement be its own transaction, which
saves two round trips.

Such a route hands its Postgres connection to the next request as it is, which
saves the round trip of a reset (`DISCARD ALL`) after every request. The
connection is still reset first when:

- the statement calls a function that is not a common built-in one, such as a
  function of your own, which might set the current user for later statements;
- the statement does not start as a read or a write of rows (`SELECT`, `INSERT`,
  `UPDATE`, `DELETE`, `WITH`, `VALUES`, `REPLACE` or `TABLE`), as `SET` does not;
- the statement's text suggests that it changes the session: `set_config`, an
  `UPDATE` of `pg_settings`, a temporary table, an advisory lock, a comment and
  the like;
- the request failed, or the connection waited more than five seconds.

A trigger or a view can also call a function that changes the session, and the
statement does not show it. If yours do, and other routes read that setting,
turn this off:

```sql
SET GLOBAL quackapi_keep_database_sessions = false;
```

Every request then starts with a clean Postgres session, as routes over attached
tables always do.

On a connection that it keeps, quackapi also has Postgres prepare the statement of such a route, so that Postgres does
not plan it again for every request. From then on the values arrive as `EXECUTE quackapi_…('42')`, so they can be
seen in `pg_stat_activity` and in a log of statements.

Behind a proxy that hands a session to another client after each transaction, such as PgBouncer with
`pool_mode = transaction`, don't use `use_transaction := false`: DuckDB's extension sends a statement in several
steps, and without a transaction around them they can land in different sessions and return another request's rows.

Postgres stops the statement of such a route when the request's time is up: quackapi sets `statement_timeout` to the
route's `TIMEOUT`, or to the server's `query_timeout_ms`, unless the session already has a shorter one. It can't do
that for a handler that DuckDB plans, such as one over an attached table. There the client gets its `504` and the
HTTP worker is busy until Postgres has finished. Give those connections a limit of their own when you attach:

```sql
ATTACH 'host=127.0.0.1 dbname=mydb options=''-c statement_timeout=30000''' AS pg (TYPE postgres);
```

Leave `standard_conforming_strings` on, as Postgres has it. With it off, DuckDB's extension writes a text with a
backslash into the SQL for an attached table in a way that lets a caller add SQL of their own.

`quackapi_serve` keeps one Postgres connection per HTTP worker and turns off the
pool's `SELECT 1` health check, unless the pool's settings were changed. After
Postgres drops idle connections, a request takes a new one. The exception is a
`POST`, `PUT`, `PATCH` or `DELETE` whose SQL uses attached tables: it can fail
once, because DuckDB may already have run another part of it. Set
`pg_pool_health_check_query` to any other query, such as `SELECT 2`, to keep the
check.

## When Postgres restarts, moves or hangs

After a restart, requests take new connections. Every connection is replaced
after ten minutes (`pg_pool_max_lifetime_millis`), and the host name is looked up
again then, so a failover through DNS needs no restart of the server.

DuckDB remembers the columns of an attached table. A running server has it look
again every 30 seconds, and at once when a column is gone, so after an
`ALTER TABLE` in Postgres a route over an attached table may show the old columns
for that long. `postgres_query` always sees the table as it is.

`TIMEOUT` and `query_timeout_ms` can't interrupt a statement that waits for
Postgres: the client gets its 504 only when Postgres answers. Let Postgres end
long statements, and let the connection notice a dead host:

```sql
ATTACH 'host=db dbname=shop connect_timeout=5 tcp_user_timeout=15000 options=''-c statement_timeout=30s'''
  AS pg (TYPE postgres);
```

If Postgres accepts connections and never answers, requests wait. Once all
128 threads do, further requests for the same routes get a 503 with `Retry-After: 5`,
so that routes without Postgres still answer. A fixed `worker_threads` leaves no
threads for that.
