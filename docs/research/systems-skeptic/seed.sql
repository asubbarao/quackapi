CREATE TABLE items AS
SELECT i::BIGINT AS id, 'item-' || i AS name, (random()*1000)::DECIMAL(10,2) AS price,
       ['tools','toys','books','food','garden','music','auto','home'][1 + (i % 8)] AS category,
       TIMESTAMP '2026-01-01' + INTERVAL (i) SECOND AS created
FROM range(1, 1000001) t(i);
ALTER TABLE items ADD PRIMARY KEY (id);
CREATE SEQUENCE order_seq;
CREATE TABLE orders (id BIGINT DEFAULT nextval('order_seq'), item_id BIGINT NOT NULL, qty INTEGER NOT NULL, note VARCHAR, ts TIMESTAMP DEFAULT current_timestamp);
CREATE TABLE counter (k INTEGER PRIMARY KEY, n BIGINT);
INSERT INTO counter VALUES (1, 0);
