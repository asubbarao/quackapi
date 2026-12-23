-- A table larger than the memory its servers get: 10 million rows, about 800 MB, in a database file of its own.
-- The two 64-character digests barely compress, so a cache cannot hold the table by packing it.
-- Usage: duckdb big.duckdb -f seed_big.sql
SET preserve_insertion_order = true;

CREATE OR REPLACE TABLE events AS
SELECT range::INTEGER AS id, (hash(range, 'customer') % 5000 + 1)::INTEGER AS customer_id, (hash(range, 'amount') % 1000000)::DOUBLE / 100 AS amount,
       sha256(range::VARCHAR) AS digest, sha256(concat('previous ', range)) AS previous
FROM range(1, 10000001);

ALTER TABLE events ADD PRIMARY KEY (id);
CHECKPOINT;
