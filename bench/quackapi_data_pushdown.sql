-- The routes of quackapi_data.sql on Postgres, sending the same SQL text that fastapi_data.py sends. One exception: /accounts casts
-- balance to text in Postgres, where FastAPI turns its Decimal into text itself. A cast around postgres_query would leave the fast path,
-- which takes only a plain SELECT * FROM postgres_query(...).

CREATE ROUTE accounts GET '/accounts'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench',
       'SELECT id, active, visits, ledger, balance::text AS balance, score, opened, updated_at, seen_at, alarm, token, encode(avatar, ''base64'') AS avatar, label FROM accounts WHERE id >= $1 ORDER BY id LIMIT $2',
       params := row($after::INTEGER, $n::BIGINT), use_transaction := false);

CREATE ROUTE wide GET '/wide'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench', 'SELECT * FROM wide WHERE id >= $1 ORDER BY id LIMIT $2',
       params := row($after::INTEGER, $n::BIGINT), use_transaction := false);

CREATE ROUTE texts GET '/texts'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench', 'SELECT id, kind, body, characters, bytes FROM texts WHERE id >= $1 ORDER BY id LIMIT $2',
       params := row($after::INTEGER, $n::BIGINT), use_transaction := false);

CREATE ROUTE order_search GET '/order-search'
  PARAM region VARCHAR DEFAULT NULL
  PARAM min_amount DOUBLE DEFAULT 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench',
       'SELECT id, region, customer, amount, quantity, note FROM orders WHERE ($1::VARCHAR IS NULL OR region = $1) AND amount >= $2 ORDER BY amount DESC, id LIMIT $3',
       params := row($region::VARCHAR, $min_amount::DOUBLE, $n::BIGINT), use_transaction := false);

CREATE ROUTE order_details GET '/order-details'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM postgres_query('bench',
       'SELECT o.id, o.amount, o.quantity, c.id AS customer_id, c.name, c.tier FROM orders o JOIN customers c ON c.name = o.customer WHERE o.id >= $1 ORDER BY o.id LIMIT $2',
       params := row($after::INTEGER, $n::BIGINT), use_transaction := false);

CREATE ROUTE tiers GET '/tiers'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
  AS SELECT * FROM postgres_query('bench',
       'SELECT c.tier, count(*) AS orders, sum(o.quantity)::BIGINT AS quantity, max(o.amount) AS largest FROM orders o JOIN customers c ON c.name = o.customer WHERE o.quantity >= $1 GROUP BY c.tier ORDER BY c.tier',
       params := row($min_quantity::INTEGER), use_transaction := false);

CREATE ROUTE export GET '/export'
  PARAM n INTEGER GE 1 LE 100000
  AS SELECT * FROM postgres_query('bench', 'SELECT id, region, customer, amount, quantity, note FROM orders ORDER BY id LIMIT $1',
       params := row($n::BIGINT), use_transaction := false);
