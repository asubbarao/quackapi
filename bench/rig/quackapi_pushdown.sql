-- Data routes on Postgres, sending the same SQL text the FastAPI app sends (postgres_query runs it on the server).

CREATE ROUTE world GET '/world/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}' AS
  SELECT * FROM postgres_query('bench', 'SELECT id, randomnumber FROM world WHERE id = $1', params := row($id::INTEGER), use_transaction := false);

CREATE ROUTE orders GET '/orders'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench',
       'SELECT id, region, customer, amount, quantity, note FROM orders WHERE id >= $1 ORDER BY id LIMIT $2',
       params := row($after::INTEGER, $n::BIGINT), use_transaction := false);

CREATE ROUTE stats GET '/stats'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
  AS SELECT * FROM postgres_query('bench',
       'SELECT region, count(*) AS orders, sum(quantity)::BIGINT AS quantity, max(amount) AS largest FROM orders WHERE quantity >= $1 GROUP BY region ORDER BY region',
       params := row($min_quantity::INTEGER), use_transaction := false);

-- The same list for the compression test. quackapi compresses any answer over 1 KB when the client accepts it.
CREATE ROUTE gzip_orders GET '/gzip/orders'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench',
       'SELECT id, region, customer, amount, quantity, note FROM orders WHERE id >= $1 ORDER BY id LIMIT $2',
       params := row($after::INTEGER, $n::BIGINT), use_transaction := false);
