CREATE ROUTE as_json GET '/json' AS SELECT id, name, price, sold_at FROM trades WHERE id < $n::BIGINT;
CREATE ROUTE as_arrow GET '/arrow' FORMAT arrow AS SELECT id, name, price, sold_at FROM trades WHERE id < $n::BIGINT;
CREATE ROUTE as_arrow_stream GET '/arrow-stream' FORMAT arrow WITH (stream := true) AS
SELECT id, name, price, sold_at FROM trades WHERE id < $n::BIGINT;
CREATE ROUTE insert_json POST '/insert-json' STATUS 201 WITH (max_request_bytes := 200000000) AS
INSERT INTO inbox
SELECT unnest(from_json($body::JSON, '[{"id":"BIGINT","name":"VARCHAR","price":"DOUBLE","sold_at":"TIMESTAMP"}]'), max_depth := 2);
CREATE ROUTE insert_arrow POST '/insert-arrow' STATUS 201
  BODY ARROW (id BIGINT, name VARCHAR, price DOUBLE, sold_at TIMESTAMP) WITH (max_request_bytes := 200000000) AS
INSERT INTO inbox SELECT * FROM quackapi_body();
