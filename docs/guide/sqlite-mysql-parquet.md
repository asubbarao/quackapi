# Routes over SQLite, MySQL and Parquet files

DuckDB reads all three, so a route can too. Which way of reading is fast differs between them.

## SQLite

```sql
INSTALL sqlite;
LOAD sqlite;
ATTACH 'shop.sqlite' AS shop (TYPE sqlite);

CREATE ROUTE order_by_id GET '/orders/:id' ENVELOPE object EMPTY STATUS 404 AS
  SELECT id::BIGINT AS id, customer, amount::DOUBLE AS amount
  FROM sqlite_query('shop', 'SELECT id, customer, amount FROM orders WHERE id = ?1', params := row($id::BIGINT));
```

`sqlite_query` sends the statement to SQLite, which can use its indexes. `SELECT * FROM shop.orders WHERE id = $id` works as
well, but the extension passes no `WHERE`, `ORDER BY` or `LIMIT` on, so SQLite reads the whole table for one row. That is fine for a report
and slow for a lookup.

Three rules for `sqlite_query`. The last two matter most, because breaking them gives a wrong result and no error:

- Every column arrives as text. Cast the ones that are numbers.
- Write parameters as `?1` and `?2`. SQLite takes `$2` for a name and numbers it by where it first stands, so
  `SET quantity = $2 WHERE id = $1` swaps the two values.
- Give an `INSERT`, `UPDATE` or `DELETE` with parameters a `RETURNING`. Without it, the extension for DuckDB 2.0.0 runs the statement
  with NULL in place of every parameter and reports success.

```sql
CREATE ROUTE set_quantity PUT '/orders/:id' ENVELOPE object EMPTY STATUS 404
  PARAM quantity INTEGER GE 0
  AS SELECT id::BIGINT AS id, quantity::BIGINT AS quantity
     FROM sqlite_query('shop', 'UPDATE orders SET quantity = ?2 WHERE id = ?1 RETURNING id, quantity',
                       params := row($id::BIGINT, $quantity::BIGINT));
```

A running server keeps the file open between the requests of such a route. DuckDB's SQLite extension otherwise
opens the file for every request, and a file that was just opened has its whole schema read again before the first
statement, which takes longer than a short statement does. Nothing is held while a file waits: each statement is
its own SQLite transaction, a write is in the file before its response, and the next request reads what any other
program wrote in between. A file that waited about five seconds is closed, also when its database was
detached. A new file that is moved to the same path is the one that the next request reads. Files are also closed when the server stops, and after a statement that is not a single `SELECT`, `INSERT`, `UPDATE`, `DELETE`, `REPLACE`, `VALUES` or `WITH`.
`SET GLOBAL quackapi_keep_database_sessions = false` opens the file for every request again.

A limit on time, a client that leaves and `quackapi_cancel_request` stop a query between two of the rows it answers.
SQLite can't be stopped while it works towards the next one, so a long `count(*)` or `ORDER BY` runs to its end, and keeps
its worker for that long. This is so for every query that DuckDB sends to SQLite. Give such a query an index, or copy
the table into DuckDB, where a query stops at once.

Attach the file once with `JOURNAL_MODE 'WAL'` so that readers and a writer do not block each other.

## MySQL

```sql
INSTALL mysql;
LOAD mysql;
ATTACH 'host=127.0.0.1 user=shop database=shop' AS shop (TYPE mysql);

CREATE ROUTE recent_orders GET '/orders'
  PARAM after BIGINT DEFAULT 0
  AS SELECT * FROM mysql_query('shop', 'SELECT id, customer, amount FROM orders WHERE id > ? ORDER BY id LIMIT 20',
                               params := row($after::BIGINT));
```

DuckDB's MySQL extension compresses everything it sends to and receives from MySQL unless told otherwise. That
pays off over a slow link. Next to the database it only costs time on both sides, so add `compress=false` to the
attach string there:

```sql
ATTACH 'host=127.0.0.1 user=shop database=shop compress=false' AS shop (TYPE mysql);
```

`mysql_query` keeps the column types. The attached table works too: the extension passes `WHERE`, `ORDER BY` and `LIMIT` on to MySQL.
The extension does not escape a backslash there, which would let a caller add SQL of their own. So when a handler compares with a text that
has a backslash, or with one that DuckDB only knows while the query runs, quackapi has DuckDB filter the rows and MySQL sends the whole table.
`mysql_query` with `params` has no such exception.

A route that is one `mysql_query` call hands its MySQL connection to the next request as it is, which saves the three round trips of a reset. A statement that uses a user variable (`@name`), a lock or a temporary table still gets its connection reset. [Routes over PostgreSQL](postgres.md#the-fastest-way-to-write-a-route) says when else it is, and how to turn this off.

MySQL stops the statement of such a route when the request's time is up. MySQL itself only does so for a `SELECT`, MariaDB for every
statement. A handler that DuckDB plans gets no such limit, and its HTTP worker is busy until the statement ends. Set `max_execution_time`
(`max_statement_time` in MariaDB) on the MySQL server to limit those too.

## Parquet files

```sql
CREATE ROUTE events_after GET '/events'
  PARAM after BIGINT DEFAULT 0
  AS SELECT * FROM read_parquet('events/*.parquet') WHERE id > $after ORDER BY id LIMIT 20;
```

A request opens the files and reads the row groups that can hold a match. If the rows are stored in the order you search by, it skips the
others. For many small lookups, copy the file into a DuckDB table with an index.

Once a table has a [row policy](policies.md#what-a-route-may-do-once-a-policy-exists), a route may only read files whose names are written in it.

[The testing rig](../../bench/rig/README.md) runs the same routes over all of these on quackapi and on FastAPI.
