-- One lookup in a table larger than the server's memory (seed_big.sql), so most requests reach the disk. Matches fastapi_data.py.
CREATE ROUTE event GET '/events/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}' AS
  SELECT id, customer_id, amount, digest FROM bench.events WHERE id = $id::INTEGER;

-- The runner asks for /json to see that the server is up.
CREATE ROUTE json_message GET '/json' ENVELOPE object AS
  SELECT 'Hello, World!' AS message;
