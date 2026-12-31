-- The routes of quackapi_data.sql on a SQLite file, sending the same SQL text that fastapi_data.py sends, without its casts.
-- Parameters are ?1 and ?2, because SQLite takes $2 for a name and numbers it by where it first stands. sqlite_query gives every column as text, so the routes cast the numbers. Reading bench.orders as a DuckDB table keeps the types, but the
-- extension sends no WHERE, ORDER BY or LIMIT to SQLite, so every request would read the whole table.

CREATE ROUTE wide GET '/wide'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT COLUMNS('^(id|n)')::BIGINT, COLUMNS('^x')::DOUBLE, COLUMNS('^t') FROM sqlite_query('bench',
       'SELECT * FROM wide WHERE id >= ?1 ORDER BY id LIMIT ?2',
       params := row($after::BIGINT, $n::BIGINT));

CREATE ROUTE texts GET '/texts'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id::BIGINT AS id, kind, body, characters::BIGINT AS characters, bytes::BIGINT AS bytes FROM sqlite_query('bench',
       'SELECT id, kind, body, characters, bytes FROM texts WHERE id >= ?1 ORDER BY id LIMIT ?2',
       params := row($after::BIGINT, $n::BIGINT));

CREATE ROUTE order_details GET '/order-details'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id::BIGINT AS id, amount::DOUBLE AS amount, quantity::BIGINT AS quantity, customer_id::BIGINT AS customer_id, name, tier FROM sqlite_query('bench',
       'SELECT o.id, o.amount, o.quantity, c.id AS customer_id, c.name, c.tier FROM orders o JOIN customers c ON c.name = o.customer WHERE o.id >= ?1 ORDER BY o.id LIMIT ?2',
       params := row($after::BIGINT, $n::BIGINT));

CREATE ROUTE order_search GET '/order-search'
  PARAM region VARCHAR DEFAULT NULL
  PARAM min_amount DOUBLE DEFAULT 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id::BIGINT AS id, region, customer, amount::DOUBLE AS amount, quantity::BIGINT AS quantity, note FROM sqlite_query('bench',
       'SELECT id, region, customer, amount, quantity, note FROM orders WHERE (?1 IS NULL OR region = ?1) AND amount >= ?2 ORDER BY amount DESC, id LIMIT ?3',
       params := row($region::VARCHAR, $min_amount::DOUBLE, $n::BIGINT));

CREATE ROUTE tiers GET '/tiers'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
  AS SELECT tier, orders::BIGINT AS orders, quantity::BIGINT AS quantity, largest::DOUBLE AS largest FROM sqlite_query('bench',
       'SELECT c.tier, count(*) AS orders, sum(o.quantity) AS quantity, max(o.amount) AS largest FROM orders o JOIN customers c ON c.name = o.customer WHERE o.quantity >= ?1 GROUP BY c.tier ORDER BY c.tier',
       params := row($min_quantity::BIGINT));

CREATE ROUTE export GET '/export'
  PARAM n INTEGER GE 1 LE 100000
  AS SELECT id::BIGINT AS id, region, customer, amount::DOUBLE AS amount, quantity::BIGINT AS quantity, note
     FROM sqlite_query('bench', 'SELECT id, region, customer, amount, quantity, note FROM orders ORDER BY id LIMIT ?1',
       params := row($n::BIGINT));
