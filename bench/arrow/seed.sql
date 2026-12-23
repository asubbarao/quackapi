CREATE TABLE trades AS
SELECT i::BIGINT AS id, 'name ' || (i % 5000) AS name, (i % 9973) / 100.0 AS price,
       TIMESTAMP '2026-01-01' + to_seconds(i::BIGINT) AS sold_at
FROM range(1000000) t(i);
CREATE TABLE inbox (id BIGINT, name VARCHAR, price DOUBLE, sold_at TIMESTAMP);
