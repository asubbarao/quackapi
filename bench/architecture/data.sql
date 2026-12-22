-- 1M items with a primary key, 20M events. Same file for every stack.
CREATE TABLE items(id INTEGER PRIMARY KEY, name VARCHAR, price DECIMAL(10,2), updated_at TIMESTAMP);
INSERT INTO items SELECT i, 'item-' || i, (i % 10000) / 100, TIMESTAMP '2026-01-01' + to_seconds(i) FROM range(1000000) t(i);
CREATE TABLE events AS
SELECT i AS id, (hash(i) % 1000000)::INTEGER AS item_id, (hash(i + 7) % 200)::INTEGER AS region,
       (hash(i + 13) % 100000) / 100.0::DOUBLE AS amount, TIMESTAMP '2026-01-01' + to_seconds(i % 31536000) AS ts
FROM range(20000000) t(i);
CREATE TABLE writes(id BIGINT, note VARCHAR);
CREATE TABLE counters(id INTEGER PRIMARY KEY, n BIGINT);
INSERT INTO counters SELECT i, 0 FROM range(100) t(i);
