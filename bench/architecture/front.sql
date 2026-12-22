-- The front owns HTTP and the small table; the scans run in a second DuckDB over the Quack protocol.
CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item GET '/items/:id' AS SELECT id, name, price, updated_at FROM items WHERE id = $id::INTEGER;
CREATE ROUTE agg GET '/agg' AS
FROM quack_query('quack:localhost:9494', 'SELECT region, count(*) AS n, sum(amount) AS total FROM events GROUP BY region ORDER BY region', token := 'bench-token-0123456789');
CREATE ROUTE heavy GET '/heavy' AS
FROM quack_query('quack:localhost:9494', 'SELECT count(*) AS n FROM (SELECT item_id, sum(amount) AS total, max(ts) AS last FROM events GROUP BY item_id HAVING total > 1)', token := 'bench-token-0123456789');
CREATE ROUTE sql POST '/sql' AS $sql;
