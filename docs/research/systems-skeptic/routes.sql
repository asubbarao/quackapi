CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item GET '/items/:id' ENVELOPE object EMPTY STATUS 404 AS
  SELECT id, name, price, category, created FROM items WHERE id = $id::BIGINT;
CREATE ROUTE search GET '/search'
  PARAM category VARCHAR MIN_LENGTH 1 MAX_LENGTH 20
  PARAM limit INTEGER DEFAULT 100 GE 1 LE 1000 AS
  SELECT id, name, price, category, created FROM items
  WHERE category = $category ORDER BY id LIMIT $limit::INTEGER;
CREATE ROUTE stats GET '/stats' AS
  SELECT category, count(*) AS n, avg(price) AS avg_price, max(created) AS latest
  FROM items GROUP BY category ORDER BY category;
CREATE ROUTE new_order POST '/orders' STATUS 201 ENVELOPE object
  PARAM item_id BIGINT GE 1
  PARAM qty INTEGER GE 1 LE 100
  PARAM note VARCHAR DEFAULT '' MAX_LENGTH 200 AS
  INSERT INTO orders (item_id, qty, note) VALUES ($item_id, $qty, $note) RETURNING id, item_id, qty, note, ts;
