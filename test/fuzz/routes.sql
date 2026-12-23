-- Routes the fuzzer sends requests to. One route per way request bytes reach a handler.
-- No handler here can fail for a valid value of its parameters, so the fuzzer treats
-- every 500 as a bug: whatever the client sent, the answer must be a 4xx.

CREATE TABLE items AS SELECT i AS id, 'item ' || i AS name FROM range(20) t(i);

-- Path
CREATE ROUTE path_int GET '/items/:id' AS SELECT id, name FROM items WHERE id = $id::INTEGER;
CREATE ROUTE path_two GET '/a/{first}/b/{second}' AS SELECT $first AS first, $second AS second;
CREATE ROUTE path_slash GET '/slash/:name/' AS SELECT $name AS name;

-- Query string: every kind of type, and every constraint
CREATE ROUTE query_types GET '/query/types'
  PARAM i INTEGER DEFAULT 1
  PARAM u UBIGINT DEFAULT 1
  PARAM h HUGEINT DEFAULT 1
  PARAM d DOUBLE DEFAULT 1
  PARAM dec DECIMAL DEFAULT 1
  PARAM b BOOLEAN DEFAULT true
  PARAM s VARCHAR DEFAULT 'x'
  AS SELECT $i::INTEGER AS i, $u::UBIGINT AS u, $h::HUGEINT AS h, $d::DOUBLE AS d, $dec::DECIMAL(18, 3) AS dec,
            $b::BOOLEAN AS b, $s::VARCHAR AS s;
CREATE ROUTE query_time GET '/query/time'
  AS SELECT $d::DATE AS d, $t::TIMESTAMP AS t, $z::TIMESTAMPTZ AS z, $u::UUID AS u, $i::INTERVAL AS i;
CREATE ROUTE query_bounds GET '/query/bounds'
  PARAM n INTEGER DEFAULT 5 GE 0 LE 100
  PARAM x DOUBLE DEFAULT 0.5 GT 0 LT 1
  PARAM t VARCHAR DEFAULT 'abc' MIN_LENGTH 1 MAX_LENGTH 8
  PARAM v VARCHAR DEFAULT '10' GE 10
  AS SELECT $n::INTEGER AS n, $x::DOUBLE AS x, $t::VARCHAR AS t, $v::VARCHAR AS v;
CREATE ROUTE query_untyped GET '/query/untyped' AS SELECT $q AS q;
CREATE ROUTE query_list GET '/query/list' AS SELECT $q::INTEGER[] AS q;
CREATE ROUTE query_variant GET '/query/variant' PARAM value VARIANT AS SELECT $value AS value;

-- Headers and cookies
CREATE ROUTE header_echo GET '/header'
  PARAM x_token HEADER DEFAULT NULL
  PARAM session COOKIE DEFAULT NULL
  PARAM user_agent HEADER DEFAULT NULL
  AS SELECT $x_token::VARCHAR AS token, $session::VARCHAR AS session, $user_agent::VARCHAR AS agent;
CREATE ROUTE redirect GET '/redirect' AS SELECT $to::VARCHAR AS location;
CREATE ROUTE cookie_set GET '/cookie' AS SELECT 'session=' || $v::VARCHAR AS set_cookie, true AS ok;

-- Bodies
CREATE ROUTE body_fields POST '/body/fields'
  AS SELECT $name::VARCHAR AS name, $age::INTEGER AS age;
CREATE ROUTE body_optional PUT '/body/optional/:id'
  PARAM price DOUBLE DEFAULT 1 GE 0
  PARAM note VARCHAR DEFAULT NULL MAX_LENGTH 20
  AS SELECT $id::INTEGER AS id, $price::DOUBLE AS price, $note::VARCHAR AS note;
CREATE ROUTE body_raw POST '/body/raw' AS SELECT length($body::VARCHAR) AS n, $body::VARCHAR AS body;
CREATE ROUTE body_type POST '/body/type'
  BODY TYPE '{"id":"INTEGER","price":"DECIMAL(9,2)","at":"TIMESTAMP","items":[{"sku":"VARCHAR","qty":"INTEGER"}]}'
  AS SELECT $body AS body;
CREATE ROUTE body_type_list POST '/body/list' BODY TYPE '["INTEGER"]' AS SELECT array_length($body) AS n;
CREATE ROUTE body_type_variant POST '/body/variant' BODY TYPE '{"d":"DECIMAL(24,4)","value":"VARIANT"}'
  AS SELECT $body.d AS d, $body.value AS value;
CREATE ROUTE body_variant POST '/body/any' PARAM value VARIANT AS SELECT typeof($value) AS kind, $value AS value;
CREATE ROUTE body_blob PUT '/body/blob' BODY BLOB AS SELECT octet_length($body) AS n, md5($body) AS hash;
CREATE ROUTE body_small POST '/body/small' WITH (max_request_bytes := 64) AS SELECT length($body::VARCHAR) AS n;
CREATE ROUTE body_upload POST '/body/upload' AS SELECT $file::VARCHAR AS content, $filename::VARCHAR AS filename;

-- Response formats and negotiation
CREATE ROUTE out_large GET '/out/large' AS SELECT repeat('x', 4096) AS payload;
CREATE ROUTE out_csv GET '/out/csv' FORMAT csv AS SELECT id, name, $q::VARCHAR AS q FROM items;
CREATE ROUTE out_ndjson GET '/out/ndjson' FORMAT ndjson AS SELECT id, $q::VARCHAR AS q FROM items;
CREATE ROUTE out_arrow GET '/out/arrow' FORMAT arrow AS SELECT id, name FROM items;
CREATE ROUTE out_arrow_stream GET '/out/arrow-stream' FORMAT arrow WITH (stream := true) AS SELECT id, name FROM items;
CREATE ROUTE body_arrow POST '/body/arrow' BODY ARROW AS SELECT * FROM quackapi_body();
CREATE ROUTE body_arrow_typed POST '/body/arrow-typed' BODY ARROW (id INTEGER, name VARCHAR) AS SELECT * FROM quackapi_body();
CREATE ROUTE out_binary GET '/out/binary' FORMAT binary AS SELECT 'abc'::BLOB AS body, 'image/png' AS content_type;
CREATE ROUTE out_html GET '/out/html' AS SELECT '<p>hi</p>' AS html;

-- Authentication
CREATE AUTH site AS API_KEY;
SELECT * FROM quackapi_add_api_key('site', 'fuzz-key', 'alice');
CREATE ROUTE auth_key GET '/auth/key' REQUIRE site AS SELECT $claims_sub AS sub;
CREATE AUTH jwt AS JWT ( SECRET 'fuzz-secret' );
CREATE ROUTE auth_jwt GET '/auth/jwt' REQUIRE jwt AS SELECT $claims_sub AS sub, $claims_role AS role;

-- Middleware sees every header, the query and the body
CREATE GROUP mw WITH (prefix='/mw');
CREATE MIDDLEWARE mw_before BEFORE GROUP mw AS
  SELECT true AS allow, NULL::INTEGER AS status, NULL::VARCHAR AS body, 'X-Seen' AS header_name,
         length($headers_json || $query_json || coalesce($body, ''))::VARCHAR AS header_value;
CREATE MIDDLEWARE mw_after AFTER GROUP mw AS SELECT true AS allow WHERE $status > 0 AND $path IS NOT NULL;
CREATE ROUTE mw_route POST '/echo' GROUP mw AS SELECT $q::VARCHAR AS q;

-- Streams
CREATE STREAM sse GET '/stream/sse' AS SELECT id, name FROM items WHERE id > coalesce($last_id::INTEGER, 15);
CREATE STREAM chat WS '/stream/ws/:room' AS SELECT $room::VARCHAR AS room, $message::VARCHAR AS message;
CREATE STREAM push WS '/stream/push' AS SELECT id FROM items;

-- GraphQL
CREATE TABLE notes (id INTEGER PRIMARY KEY, item INTEGER, body VARCHAR, extra JSON, day DATE);
INSERT INTO notes SELECT i, i % 16, 'note ' || i, '{"n": [1]}', DATE '2026-01-01' FROM range(40) t(i);
CREATE GRAPHQL RELATION subject ON notes (item) REFERENCES items (id) INVERSE notes;
CREATE GRAPHQL FOR TABLE items, notes;
CREATE GRAPHQL ROUTE items_api POST '/gql' FROM items, notes WRITABLE (UPDATE), ROUTE path_int, ROUTE body_fields;
