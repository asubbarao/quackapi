-- The same tables as Parquet files, and a DuckDB file that holds only views of them, so the routes of the DuckDB servers work as they are.
-- The rows stay in the order of their ids, and a row group holds 10,000 of them: a page can skip the groups before it.
-- Parquet has no HUGEINT, which DuckDB would write as a rounded DOUBLE, so ledger is a DECIMAL.
-- Usage: mkdir -p $PARQUET_DIR; duckdb $PARQUET_DB -cmd "LOAD quackapi" -cmd "ATTACH '$BENCH_DB' AS source (READ_ONLY)" -f seed_parquet.sql

WITH files AS (
    SELECT table_name, concat(getenv('PARQUET_DIR'), '/', table_name, '.parquet') AS path,
           CASE table_name WHEN 'accounts' THEN ' REPLACE (ledger::DECIMAL(38, 0) AS ledger)' ELSE '' END AS replaced
    FROM UNNEST(['world', 'orders', 'accounts', 'customers', 'wide', 'texts', 'vectors']) AS t(table_name)
), written AS MATERIALIZED (
    SELECT table_name, path, array_agg(quackapi_selfdispatch(format('COPY (SELECT *{} FROM source.{}) TO ''{}'' (ROW_GROUP_SIZE 10000)', replaced, table_name, path))) AS receipts
    FROM files GROUP BY ALL
), viewed AS MATERIALIZED (
    SELECT table_name, copied, array_agg(quackapi_selfdispatch(format('CREATE OR REPLACE VIEW {} AS FROM read_parquet(''{}'')', table_name, path))) AS receipts
    FROM written CROSS JOIN UNNEST(receipts) AS u(copied) GROUP BY ALL
)
SELECT table_name, copied.status AS copy_status, viewed_as.status AS view_status, coalesce(copied.error, viewed_as.error) AS error
FROM viewed CROSS JOIN UNNEST(receipts) AS u(viewed_as) ORDER BY table_name;
