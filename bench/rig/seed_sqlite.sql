-- Copies the tables the SQLite routes use into a SQLite file. sqlite_query sends the DDL as it is: tables that DuckDB creates there get
-- BIGINT keys, which SQLite keeps in a second index, and nobody writes a SQLite schema that way.
-- customers goes without its nested columns, and accounts and vectors stay out: SQLite has no date, decimal, UUID or list type.
-- Usage: duckdb bench.duckdb -cmd "LOAD sqlite_scanner" -cmd "ATTACH '$SQLITE_DB' AS lite (TYPE sqlite, JOURNAL_MODE 'WAL')" -f seed_sqlite.sql

FROM sqlite_query('lite', 'CREATE TABLE world (id INTEGER PRIMARY KEY, randomnumber INTEGER NOT NULL)');
FROM sqlite_query('lite', 'CREATE TABLE orders (id INTEGER PRIMARY KEY, region TEXT, customer TEXT, amount REAL, quantity INTEGER, note TEXT)');
FROM sqlite_query('lite', 'CREATE TABLE customers (id INTEGER PRIMARY KEY, name TEXT UNIQUE, tier TEXT)');
FROM sqlite_query('lite', 'CREATE TABLE texts (id INTEGER PRIMARY KEY, kind TEXT, body TEXT, characters INTEGER, bytes INTEGER)');
INSERT INTO lite.world FROM world;
INSERT INTO lite.orders FROM orders;
INSERT INTO lite.customers SELECT id, name, tier::VARCHAR FROM customers;
INSERT INTO lite.texts FROM texts;
CREATE TABLE lite.wide AS FROM wide;
FROM sqlite_query('lite', 'CREATE UNIQUE INDEX wide_id ON wide (id)');
FROM sqlite_query('lite', 'ANALYZE');
