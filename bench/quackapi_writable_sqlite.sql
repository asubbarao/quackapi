-- quackapi_writable.sql on a SQLite file the server owns (seed_sqlite_writable.sql). Every write commits before its answer.
-- SQLite lets one write in at a time and the others wait, so nothing here can lose a conflict.
-- Every statement that takes a parameter has RETURNING: without it, version e223dc0149 of the extension runs the statement with NULL in
-- place of each parameter and reports success. The tests 'moves are stored' and 'deleted row is gone' watch for that.

CREATE ROUTE stock GET '/stock/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}' AS
  SELECT id::BIGINT AS id, quantity::BIGINT AS quantity FROM sqlite_query('bench', 'SELECT id, quantity FROM stock WHERE id = ?1', params := row($id::BIGINT));

CREATE ROUTE add_move POST '/stock-moves' STATUS 201 ENVELOPE object
  PARAM stock_id INTEGER GE 1
  PARAM change INTEGER GE -1000 LE 1000
  AS SELECT stock_id::INTEGER AS stock_id, change::INTEGER AS change FROM sqlite_query('bench',
       'INSERT INTO stock_moves VALUES (?1, ?2) RETURNING stock_id, change', params := row($stock_id::BIGINT, $change::BIGINT));

-- Many rows in one request: a list of objects in the body, one statement, one commit. INSERT INTO bench.stock_moves would read the schema first,
-- and SQLite turns away a transaction that read before another one wrote.
CREATE ROUTE add_moves POST '/stock-moves/batch' STATUS 201 ENVELOPE object
  BODY TYPE '{"moves":[{"stock_id":"INTEGER","change":"INTEGER"}]}'
  AS SELECT count(*) AS "Count" FROM sqlite_query('bench',
       'INSERT INTO stock_moves SELECT value ->> ''stock_id'', value ->> ''change'' FROM json_each(?1) RETURNING 1', params := row(to_json($body.moves)::VARCHAR));

CREATE ROUTE set_stock PUT '/stock/:id' ENVELOPE object EMPTY STATUS 404 BODY '{"detail":"Not Found"}'
  PARAM quantity INTEGER GE 0
  AS SELECT id::INTEGER AS id, quantity::INTEGER AS quantity FROM sqlite_query('bench',
       'UPDATE stock SET quantity = ?2 WHERE id = ?1 RETURNING id, quantity', params := row($id::BIGINT, $quantity::BIGINT));

CREATE ROUTE remove_stock DELETE '/stock/:id' STATUS 204 AS
  SELECT * FROM sqlite_query('bench', 'DELETE FROM stock WHERE id = ?1 RETURNING id', params := row($id::BIGINT));

CREATE ROUTE total_moves GET '/stock-moves/total' ENVELOPE object AS
  SELECT moves::BIGINT AS moves, stock_ids::BIGINT AS stock_ids, changes::BIGINT AS changes FROM sqlite_query('bench',
       'SELECT count(*) AS moves, sum(stock_id) AS stock_ids, sum(change) AS changes FROM stock_moves');

-- Not measured. The runner puts the tables back with these before each repeat, as in quackapi_writable.sql.
CREATE ROUTE refill_stock POST '/stock/refill' ENVELOPE object AS
  SELECT rowcount AS "Count" FROM sqlite_query('bench',
    'WITH RECURSIVE ids(id) AS (SELECT 1 UNION ALL SELECT id + 1 FROM ids WHERE id < 2000000) INSERT INTO stock SELECT id, 0 FROM ids WHERE id NOT IN (SELECT id FROM stock)');

CREATE ROUTE clear_moves DELETE '/stock-moves' ENVELOPE object AS
  SELECT rowcount AS "Count" FROM sqlite_query('bench', 'DELETE FROM stock_moves');

-- The runner asks for /json to see that the server is up.
CREATE ROUTE json_message GET '/json' ENVELOPE object AS
  SELECT 'Hello, World!' AS message;
