-- Copies the plain tables to Postgres. Usage: duckdb bench.duckdb -cmd "LOAD postgres" -cmd "ATTACH '$PG_DSN' AS pg (TYPE postgres)" -f seed_postgres.sql -f seed_rich_postgres.sql
CREATE OR REPLACE TABLE pg.world AS FROM world;
CREATE OR REPLACE TABLE pg.orders AS FROM orders;
CREATE OR REPLACE TABLE pg.writes AS FROM writes;
CALL postgres_execute('pg', 'ALTER TABLE world ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ALTER TABLE orders ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ANALYZE');
