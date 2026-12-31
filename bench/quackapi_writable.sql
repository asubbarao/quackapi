-- Insert, update, delete and read on a DuckDB file the server owns (seed_writable.sql). They match fastapi_data.py.
-- Every write commits, and so reaches the disk, before its answer. A write that loses a conflict is run again by quackapi.

CREATE ROUTE stock GET '/stock/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}' AS
  SELECT id, quantity FROM bench.stock WHERE id = $id::INTEGER;

CREATE ROUTE add_move POST '/stock-moves' STATUS 201 ENVELOPE object
  PARAM stock_id INTEGER GE 1
  PARAM change INTEGER GE -1000 LE 1000
  AS INSERT INTO bench.stock_moves VALUES ($stock_id, $change) RETURNING stock_id, change;

-- Many rows in one request: a list of objects in the body, one statement, one commit.
CREATE ROUTE add_moves POST '/stock-moves/batch' STATUS 201 ENVELOPE object
  BODY TYPE '{"moves":[{"stock_id":"INTEGER","change":"INTEGER"}]}'
  AS INSERT INTO bench.stock_moves SELECT move.stock_id, move.change FROM (SELECT UNNEST($body.moves) AS move);

CREATE ROUTE set_stock PUT '/stock/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}'
  PARAM quantity INTEGER GE 0
  AS UPDATE bench.stock SET quantity = $quantity WHERE id = $id::INTEGER RETURNING id, quantity;

CREATE ROUTE remove_stock DELETE '/stock/:id' STATUS 204 AS
  DELETE FROM bench.stock WHERE id = $id::INTEGER;

CREATE ROUTE total_moves GET '/stock-moves/total' ENVELOPE object AS
  SELECT count(*) AS moves, sum(stock_id)::BIGINT AS stock_ids, sum(change)::BIGINT AS changes FROM bench.stock_moves;

-- Not measured. The runner calls these before each repeat of a test that deletes or inserts, so the hundredth repeat finds the tables of the first,
-- and the faster server isn't left with fewer rows to delete.
CREATE ROUTE refill_stock POST '/stock/refill' ENVELOPE object AS
  INSERT INTO bench.stock SELECT range::INTEGER, 0 FROM range(1, 2000001) WHERE range::INTEGER NOT IN (SELECT id FROM bench.stock);

CREATE ROUTE clear_moves DELETE '/stock-moves' ENVELOPE object AS
  DELETE FROM bench.stock_moves;

-- The runner asks for /json to see that the server is up.
CREATE ROUTE json_message GET '/json' ENVELOPE object AS
  SELECT 'Hello, World!' AS message;
