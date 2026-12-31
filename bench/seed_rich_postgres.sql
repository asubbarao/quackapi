-- Copies the tables of seed_rich.sql that the Postgres routes use. Load the postgres extension first; PG_DSN names the database.
-- customers goes without its nested columns, which Postgres would store in another shape. NaN and the year 9999 survive the copy.
-- Usage: duckdb bench.duckdb -cmd "LOAD postgres" -cmd "ATTACH '$PG_DSN' AS pg (TYPE postgres)" -f seed_rich_postgres.sql

CREATE OR REPLACE TABLE pg.accounts AS SELECT * REPLACE (ledger::DECIMAL(38, 0) AS ledger) FROM accounts;
CREATE OR REPLACE TABLE pg.customers AS SELECT id, name, tier::VARCHAR AS tier FROM customers;
CREATE OR REPLACE TABLE pg.wide AS FROM wide;
CREATE OR REPLACE TABLE pg.texts AS FROM texts;
CALL postgres_execute('pg', 'ALTER TABLE accounts ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ALTER TABLE customers ADD PRIMARY KEY (id), ADD UNIQUE (name)');
CALL postgres_execute('pg', 'ALTER TABLE wide ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ALTER TABLE texts ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ANALYZE');
