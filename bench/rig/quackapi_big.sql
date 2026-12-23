-- One lookup in a table larger than the server's memory (seed_big.sql), so most requests reach the disk. Matches fastapi_data.py.
CREATE ROUTE event GET '/events/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}' AS
  SELECT id, customer_id, amount, digest FROM bench.events WHERE id = $id::INTEGER;
