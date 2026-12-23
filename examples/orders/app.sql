-- An orders API: one table, five endpoints, one API key. See README.md in this folder.
--
--   duckdb orders.duckdb -f examples/orders/app.sql
--
-- It serves on http://127.0.0.1:8000 until you press Ctrl-C. Orders you add are kept in orders.duckdb.

LOAD quackapi;

-- Don't print a result for every statement below.
.mode trash

-- The data. The first start creates 1,000 orders; later starts keep what is there.

CREATE TABLE IF NOT EXISTS orders AS
SELECT range::INTEGER AS id,
       ['north', 'south', 'east', 'west'][(hash(range, 1) % 4 + 1)::INTEGER] AS region,
       concat('customer-', hash(range, 2) % 50) AS customer,
       (hash(range, 3) % 100000)::DOUBLE / 100 AS amount,
       (hash(range, 4) % 20 + 1)::INTEGER AS quantity
FROM range(1, 1001);

CREATE UNIQUE INDEX IF NOT EXISTS orders_by_id ON orders (id);

-- New orders are numbered from 1001.
CREATE SEQUENCE IF NOT EXISTS order_ids START 1001;

-- Who may add orders. Only a hash of the key is stored. Change it before you use this for anything real.

CREATE AUTH staff AS API_KEY;
FROM quackapi_add_api_key('staff', 'demo-key', 'demo');

-- One order, or 404.
CREATE ROUTE get_order GET '/orders/:id' ENVELOPE object EMPTY STATUS 404 AS
SELECT id, region, customer, amount, quantity
FROM orders
WHERE id = $id::INTEGER;

-- A page of orders. For the next page, pass the last id you saw as `after`.
CREATE ROUTE list_orders GET '/orders'
  PARAM after INTEGER DEFAULT 0 GE 0
  PARAM n INTEGER DEFAULT 20 GE 1 LE 1000
AS
SELECT id, region, customer, amount, quantity
FROM orders
WHERE id > $after
ORDER BY id
LIMIT $n;

-- Totals per region.
CREATE ROUTE order_stats GET '/stats'
  PARAM min_quantity INTEGER DEFAULT 0 GE 0
AS
SELECT region, count(id) AS orders, sum(quantity)::BIGINT AS quantity, max(amount) AS largest
FROM orders
WHERE quantity >= $min_quantity
GROUP BY region
ORDER BY region;

-- Add an order. The key is checked first, then every field; a bad request never reaches the INSERT.
CREATE ROUTE add_order POST '/orders' STATUS 201 REQUIRE staff ENVELOPE object
  PARAM region VARCHAR MIN_LENGTH 1 MAX_LENGTH 32
  PARAM customer VARCHAR MIN_LENGTH 1 MAX_LENGTH 64
  PARAM amount DOUBLE GE 0
  PARAM quantity INTEGER GE 1 LE 1000
AS
INSERT INTO orders BY NAME
SELECT nextval('order_ids')::INTEGER AS id, $region AS region, $customer AS customer,
       $amount AS amount, $quantity AS quantity
RETURNING *;

-- A web page: a single column named html is sent as HTML.
CREATE ROUTE home GET '/' AS
SELECT concat('<h1>Orders</h1><p>', count(id), ' orders. <a href="/docs">Try the API</a></p>') AS html
FROM orders;

.print Orders API: http://127.0.0.1:8000 (press Ctrl-C to stop)
-- Only this machine can reach the server, unless QUACKAPI_HOST says otherwise. The Docker image sets it.
FROM quackapi_serve(8000, host := coalesce(nullif(getenv('QUACKAPI_HOST'), ''), '127.0.0.1'), block := true);
