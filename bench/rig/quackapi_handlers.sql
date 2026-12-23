-- The SQL that answers each FastAPI route. This is the only part of quackapi's side written by hand: generate.sql reads the
-- method, path, parameters, limits, status and errors from fastapi_app.py. A Python function body cannot be turned into SQL.
-- `backend` is the store it reads; NULL works on both. `also_under` serves the same route under a second path prefix as well.
CREATE OR REPLACE VIEW handlers AS
SELECT UNNEST([
    {handler: 'plaintext', backend: NULL, sql: $$SELECT 'Hello, World!' AS text$$, also_under: NULL},
    {handler: 'json_message', sql: $$SELECT 'Hello, World!' AS message$$},
    {handler: 'create_item', sql: $$SELECT $name AS name, $price AS price, $quantity AS quantity$$},
    {handler: 'secure', sql: $$SELECT true AS ok$$},
    {handler: 'create_note', sql: $$SELECT length($note) AS characters$$},
    {handler: 'upload', sql: $$SELECT $file_filename::VARCHAR AS filename, strlen($file::VARCHAR) AS bytes$$},
    {handler: 'events', sql: $$SELECT i AS id, 'tick' AS message FROM range(100) AS r(i)$$},
    {handler: 'world', backend: 'duckdb', sql: $$SELECT id, randomnumber FROM bench.world WHERE id = $id::INTEGER$$},
    {handler: 'orders', backend: 'duckdb', also_under: '/gzip',
     sql: $$SELECT id, region, customer, amount, quantity, note FROM bench.orders WHERE id >= $after ORDER BY id LIMIT $n$$},
    {handler: 'stats', backend: 'duckdb',
     sql: $$SELECT region, count(*) AS orders, sum(quantity)::BIGINT AS quantity, max(amount) AS largest FROM bench.orders WHERE quantity >= $min_quantity GROUP BY region ORDER BY region$$},
    {handler: 'world', backend: 'postgres',
     sql: $$SELECT * FROM postgres_query('bench', 'SELECT id, randomnumber FROM world WHERE id = $1', params := row($id::INTEGER), use_transaction := false)$$},
    {handler: 'orders', backend: 'postgres', also_under: '/gzip',
     sql: $$SELECT * FROM postgres_query('bench', 'SELECT id, region, customer, amount, quantity, note FROM orders WHERE id >= $1 ORDER BY id LIMIT $2', params := row($after::INTEGER, $n::BIGINT), use_transaction := false)$$},
    {handler: 'stats', backend: 'postgres',
     sql: $$SELECT * FROM postgres_query('bench', 'SELECT region, count(*) AS orders, sum(quantity)::BIGINT AS quantity, max(amount) AS largest FROM orders WHERE quantity >= $1 GROUP BY region ORDER BY region', params := row($min_quantity::INTEGER), use_transaction := false)$$},
    {handler: 'write', backend: 'postgres',
     sql: $$SELECT * FROM postgres_query('bench', 'INSERT INTO writes (id, note) VALUES ($1, $2) RETURNING id', params := row($id::BIGINT, $note::VARCHAR), use_transaction := false)$$}
], recursive := true);
