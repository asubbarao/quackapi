-- The tables a server may change. The delete test only uses ids above a million, so the other tests keep their rows. Each server gets a fresh file of its own at every start, so no write reaches the other's data.
CREATE TABLE stock AS
SELECT range::INTEGER AS id, (hash(range, 'stock') % 1000)::INTEGER AS quantity FROM range(1, 2000001);

CREATE TABLE stock_moves (stock_id INTEGER, change INTEGER);

ALTER TABLE stock ADD PRIMARY KEY (id);
CHECKPOINT;
