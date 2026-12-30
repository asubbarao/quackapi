-- Routes over the awkward half of the data set (seed_rich.sql), read from the DuckDB file. They match fastapi_data.py one for one.
-- Two values have no JSON form that everyone agrees on, so the SQL settles them: money is text, as Pydantic sends a Decimal,
-- and bytes are base64, which FastAPI needs too.

CREATE ROUTE accounts GET '/accounts'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * REPLACE (balance::VARCHAR AS balance, to_base64(avatar) AS avatar)
     FROM bench.accounts WHERE id >= $after ORDER BY id LIMIT $n;

CREATE ROUTE customers GET '/customers'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id, name, tier, address, tags, preferences, visits, settings FROM bench.customers WHERE id >= $after ORDER BY id LIMIT $n;

CREATE ROUTE wide GET '/wide'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT * FROM bench.wide WHERE id >= $after ORDER BY id LIMIT $n;

CREATE ROUTE texts GET '/texts'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id, kind, body, characters, bytes FROM bench.texts WHERE id >= $after ORDER BY id LIMIT $n;

CREATE ROUTE vectors GET '/vectors'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id, embedding FROM bench.vectors WHERE id >= $after ORDER BY id LIMIT $n;

-- A search page: one statement serves every combination of filters, so the database cannot plan for the one that was sent.
CREATE ROUTE order_search GET '/order-search'
  PARAM region VARCHAR DEFAULT NULL
  PARAM min_amount DOUBLE DEFAULT 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT id, region, customer, amount, quantity, note FROM bench.orders
     WHERE ($region::VARCHAR IS NULL OR region = $region) AND amount >= $min_amount ORDER BY amount DESC, id LIMIT $n;

-- The join: a page of orders with the customer each belongs to, and revenue by tier over all of them.
CREATE ROUTE order_details GET '/order-details'
  PARAM after INTEGER GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 5000
  AS SELECT o.id, o.amount, o.quantity, c.id AS customer_id, c.name, c.tier
     FROM bench.orders o JOIN bench.customers c ON c.name = o.customer WHERE o.id >= $after ORDER BY o.id LIMIT $n;

CREATE ROUTE tiers GET '/tiers'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
  AS SELECT c.tier, count(*) AS orders, sum(o.quantity)::BIGINT AS quantity, max(o.amount) AS largest
     FROM bench.orders o JOIN bench.customers c ON c.name = o.customer WHERE o.quantity >= $min_quantity GROUP BY c.tier ORDER BY c.tier;

-- One route for every response size: a row is about 120 bytes of JSON, so n = 1 to 100000 is 120 bytes to 12 MB.
CREATE ROUTE export GET '/export'
  PARAM n INTEGER GE 1 LE 100000
  AS SELECT id, region, customer, amount, quantity, note FROM bench.orders ORDER BY id LIMIT $n;
