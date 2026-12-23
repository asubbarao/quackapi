-- The routes of quackapi_data.sql on MySQL, sending the same SQL text that fastapi_data.py sends, in MySQL's spelling.

CREATE ROUTE wide GET '/wide'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM mysql_query('bench', 'SELECT * FROM wide WHERE id >= ? ORDER BY id LIMIT ?',
       params := row($after::INTEGER, $n::BIGINT));

CREATE ROUTE texts GET '/texts'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM mysql_query('bench', 'SELECT id, kind, body, characters, bytes FROM texts WHERE id >= ? ORDER BY id LIMIT ?',
       params := row($after::INTEGER, $n::BIGINT));

CREATE ROUTE order_search GET '/order-search'
  PARAM region VARCHAR DEFAULT NULL
  PARAM min_amount DOUBLE DEFAULT 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM mysql_query('bench',
       'SELECT id, region, customer, amount, quantity, note FROM orders WHERE (? IS NULL OR region = ?) AND amount >= ? ORDER BY amount DESC, id LIMIT ?',
       params := row($region::VARCHAR, $region::VARCHAR, $min_amount::DOUBLE, $n::BIGINT));

CREATE ROUTE order_details GET '/order-details'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM mysql_query('bench',
       'SELECT o.id, o.amount, o.quantity, c.id AS customer_id, c.name, c.tier FROM orders o JOIN customers c ON c.name = o.customer WHERE o.id >= ? ORDER BY o.id LIMIT ?',
       params := row($after::INTEGER, $n::BIGINT));

CREATE ROUTE tiers GET '/tiers'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
  AS SELECT * FROM mysql_query('bench',
       'SELECT c.tier, count(*) AS orders, CAST(sum(o.quantity) AS SIGNED) AS quantity, max(o.amount) AS largest FROM orders o JOIN customers c ON c.name = o.customer WHERE o.quantity >= ? GROUP BY c.tier ORDER BY c.tier',
       params := row($min_quantity::INTEGER));

CREATE ROUTE export GET '/export'
  PARAM n INTEGER GE 1 LE 100000
  AS SELECT * FROM mysql_query('bench', 'SELECT id, region, customer, amount, quantity, note FROM orders ORDER BY id LIMIT ?',
       params := row($n::BIGINT));
