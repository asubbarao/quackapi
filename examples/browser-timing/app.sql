-- A page whose requests are slow for different reasons, and the timings that tell them apart. See README.md.
--
--   cd examples/browser-timing && duckdb timings.duckdb -f app.sql
--
-- It serves on http://127.0.0.1:8000 until you press Ctrl-C.

LOAD quackapi;
.mode trash

CREATE TABLE IF NOT EXISTS orders AS
SELECT id::INTEGER AS id, concat('customer-', id % 1000) AS customer, (id * 1.25)::DECIMAL(12, 2) AS total
FROM range(1, 200001) numbers(id);

-- Fast.
CREATE ROUTE order_get GET '/orders/:id' ENVELOPE object EMPTY STATUS 404
  PARAM id INTEGER
AS SELECT id, customer, total FROM orders WHERE id = $id;

-- Slow SQL: it sorts hashes of every order, many times over.
CREATE ROUTE report GET '/report' AS
SELECT count(DISTINCT hash(id, round)) AS lines FROM orders, range(20) rounds(round);

-- A large answer.
CREATE ROUTE export GET '/export' AS SELECT id, customer, total FROM orders;

-- Twelve of these at once: over HTTP/1.1 a browser sends six and lets the others wait.
CREATE ROUTE chart GET '/charts/:id'
  PARAM id INTEGER
AS SELECT $id AS id, count(DISTINCT hash(id, round)) AS value FROM orders, range(4) rounds(round);

CREATE STATIC assets '/static' FROM './static';

.read timings.sql

FROM quackapi_serve(coalesce(getenv('PORT')::INTEGER, 8000), server_timing := true, block := true);
