-- quackapi half of the comparison. The routes match fastapi_app.py one for one.
-- Routes that touch no data. The data routes are in quackapi_tables.sql and quackapi_pushdown.sql.

CREATE AUTH bench_key AS API_KEY;
SELECT * FROM quackapi_add_api_key('bench_key', 'bench-secret', 'bench');

CREATE ROUTE plaintext GET '/plaintext' AS
  SELECT 'Hello, World!' AS text;

CREATE ROUTE json_message GET '/json' ENVELOPE object AS
  SELECT 'Hello, World!' AS message;

CREATE ROUTE secure GET '/secure' REQUIRE bench_key ENVELOPE object AS
  SELECT true AS ok;

CREATE ROUTE create_item POST '/items' STATUS 201 ENVELOPE object
  PARAM name VARCHAR MIN_LENGTH 1 MAX_LENGTH 32
  PARAM price DOUBLE GE 0 LE 10000
  PARAM quantity INTEGER GE 1 LE 1000
  AS SELECT $name AS name, $price AS price, $quantity AS quantity;
