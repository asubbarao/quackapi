-- Builds the one data set both servers read. Deterministic: hash() stands in for random().
-- world (10,000 rows) follows TechEmpower's World table; orders (100,000 rows) feeds the list and aggregate routes.
-- Usage: duckdb bench.duckdb -f seed.sql

CREATE OR REPLACE TABLE world AS
SELECT range::INTEGER AS id, (hash(range) % 10000 + 1)::INTEGER AS randomnumber
FROM range(1, 10001);

CREATE OR REPLACE TABLE orders AS
SELECT range::INTEGER AS id,
       ['north', 'south', 'east', 'west'][(hash(range, 1) % 4 + 1)::INTEGER] AS region,
       concat('customer-', hash(range, 2) % 5000) AS customer,
       ((hash(range, 3) % 1000000)::DOUBLE / 100)::DOUBLE AS amount,
       (hash(range, 4) % 20 + 1)::INTEGER AS quantity,
       concat('Order "', range, '" for café & co') AS note
FROM range(1, 100001);

CREATE OR REPLACE TABLE writes (id BIGINT, note VARCHAR);

ALTER TABLE world ADD PRIMARY KEY (id);
ALTER TABLE orders ADD PRIMARY KEY (id);
CHECKPOINT;
