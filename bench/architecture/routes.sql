CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item GET '/items/:id' AS SELECT id, name, price, updated_at FROM items WHERE id = $id::INTEGER;
CREATE ROUTE rows GET '/rows' PARAM n INTEGER DEFAULT 1000 LE 200000 AS SELECT * FROM items ORDER BY id LIMIT $n::INTEGER;
CREATE ROUTE agg GET '/agg' AS SELECT region, count(*) AS n, sum(amount) AS total FROM events GROUP BY region ORDER BY region;
CREATE ROUTE heavy GET '/heavy' AS
SELECT count(*) AS n FROM (SELECT item_id, sum(amount) AS total, max(ts) AS last FROM events GROUP BY item_id HAVING total > 1);
-- 20M groups: does not fit in a 1 GB memory_limit.
CREATE ROUTE huge GET '/huge' AS
SELECT count(*) AS n FROM (SELECT id, any_value(ts) AS ts, sum(amount) AS total FROM events GROUP BY id HAVING total >= 0);
CREATE ROUTE write POST '/writes' STATUS 201 AS
INSERT INTO writes SELECT $id::BIGINT, $note::VARCHAR RETURNING id;
CREATE ROUTE bump POST '/bump/:id' AS UPDATE counters SET n = n + 1 WHERE id = $id::INTEGER RETURNING n;
CREATE ROUTE sql POST '/sql' AS $sql;
