-- Data routes over attached tables. `bench` is the read-only DuckDB file, or the Postgres database in the attach variant.

CREATE ROUTE world GET '/world/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}' AS
  SELECT id, randomnumber FROM bench.world WHERE id = $id::INTEGER;

CREATE ROUTE orders GET '/orders'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id, region, customer, amount, quantity, note
     FROM bench.orders WHERE id >= $after ORDER BY id LIMIT $n;

CREATE ROUTE stats GET '/stats'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
  AS SELECT region, count(*) AS orders, sum(quantity)::BIGINT AS quantity, max(amount) AS largest
     FROM bench.orders WHERE quantity >= $min_quantity GROUP BY region ORDER BY region;

-- The same list for the compression test. quackapi compresses any answer over 1 KB when the client accepts it.
CREATE ROUTE gzip_orders GET '/gzip/orders'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id, region, customer, amount, quantity, note
     FROM bench.orders WHERE id >= $after ORDER BY id LIMIT $n;
