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
CREATE ROUTE body_rows POST '/body/rows'
  BODY CSV, NDJSON, PARQUET, ARROW (id INTEGER, name VARCHAR, l INTEGER[], s STRUCT(a DATE, b VARCHAR), j JSON)
  AS SELECT * FROM quackapi_body() ORDER BY id;
-- The policies below refuse read_blob() and quackapi_run_lines(), so these do without.
CREATE ROUTE body_file POST '/body/file' PARAM f FILE PARAM note VARCHAR DEFAULT ''
  AS SELECT $f.filename AS name, $f.content_type AS type, $f.size AS size, $note AS note;
CREATE ROUTE body_files POST '/body/files' PARAM f FILE[] MAX_ITEMS 3 AS SELECT [x.filename FOR x IN $f] AS names;
SET GLOBAL quackapi_run_programs = ['cat'];
CREATE ROUTE run_program POST '/run' BODY BLOB PARAM name VARCHAR DEFAULT 'x'
  AS SELECT r.exit_code, r.stdout FROM (SELECT quackapi_run(['cat', '-'], stdin := $body, env := MAP {'NAME': $name}) AS r);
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

-- One column of every type, for query values, typed bodies, filters and page tokens
CREATE TYPE mood AS ENUM ('happy', 'so so');
CREATE ROUTE path_rest GET '/rest/{id}/{name:path}' AS SELECT $id AS id, $name AS name;
CREATE ROUTE param_types GET '/param/types'
  PARAM dec DECIMAL(9, 2) DEFAULT NULL
  PARAM wide DECIMAL(38, 10) DEFAULT NULL
  PARAM iv INTERVAL DEFAULT NULL
  PARAM u UUID DEFAULT NULL
  PARAM bits BIT DEFAULT NULL
  PARAM bytes BLOB DEFAULT NULL
  PARAM m mood DEFAULT NULL
  PARAM h UHUGEINT DEFAULT NULL
  PARAM ns TIMESTAMP_NS DEFAULT NULL
  PARAM sec TIMESTAMP_S DEFAULT NULL
  PARAM ms TIMESTAMP_MS DEFAULT NULL
  PARAM tz TIMESTAMPTZ DEFAULT NULL
  PARAM ttz TIMETZ DEFAULT NULL
  PARAM t TIME DEFAULT NULL
  PARAM big BIGNUM DEFAULT NULL
  PARAM f FLOAT DEFAULT NULL
  PARAM tiny TINYINT DEFAULT NULL
  AS SELECT $dec AS dec, $wide AS wide, $iv AS iv, $u AS u, $bits AS bits, $bytes AS bytes, $m AS m, $h AS h, $ns AS ns,
            $sec AS sec, $ms AS ms, $tz AS tz, $ttz AS ttz, $t AS t, $big AS big, $f AS f, $tiny AS tiny;
CREATE ROUTE param_lists GET '/param/lists'
  PARAM l INTEGER[] DEFAULT NULL MAX_ITEMS 5
  PARAM d DATE[] DEFAULT NULL
  PARAM m mood[] DEFAULT NULL
  PARAM b BLOB[] DEFAULT NULL
  AS SELECT $l AS l, $d AS d, $m AS m, $b AS b;
CREATE ROUTE param_pattern GET '/param/pattern'
  PARAM code VARCHAR PATTERN '^[A-Z]{2,3}-\d+$'
  PARAM n INTEGER DEFAULT 10 MULTIPLE_OF 5
  PARAM x DOUBLE DEFAULT 0.5 MULTIPLE_OF 0.25
  WITH (extra := 'forbid')
  AS SELECT $code AS code, $n AS n, $x AS x;
CREATE ROUTE body_nested POST '/body/nested'
  PARAM s STRUCT(a INTEGER, b STRUCT(c VARCHAR, d DECIMAL(9, 2)[]), e mood) DEFAULT NULL
  PARAM l STRUCT(k VARCHAR, v TIMESTAMP)[] DEFAULT NULL
  PARAM m MAP(VARCHAR, INTEGER[]) DEFAULT NULL
  PARAM a INTEGER[3] DEFAULT NULL
  PARAM j JSON DEFAULT NULL
  PARAM u UNION(num INTEGER, str VARCHAR) DEFAULT NULL
  AS SELECT $s AS s, $l AS l, $m AS m, $a AS a, $j AS j, $u AS u;
CREATE ROUTE body_types POST '/body/types'
  BODY TYPE '{"iv":"INTERVAL","h":"HUGEINT","ns":"TIMESTAMP_NS","ttz":"TIMETZ","t":"TIME","u":"UUID","m":"mood","map":"MAP(VARCHAR, DATE)","f":"FLOAT"}'
  AS SELECT $body AS body;
CREATE ROUTE body_variant_csv POST '/body/variant-csv' FORMAT csv BODY TYPE '{"value":"VARIANT"}' AS SELECT $body.value AS value;
CREATE ROUTE body_uploads POST '/body/uploads'
  PARAM photos UPLOAD[] MAX_ITEMS 3 PARAM cover UPLOAD DEFAULT NULL PARAM title VARCHAR DEFAULT ''
  AS SELECT len($photos) AS n, [f.filename FOR f IN $photos] AS names, [md5(f.content) FOR f IN $photos] AS hashes,
            $cover.content_type AS cover, $title AS title;

-- Pages, cached answers, and columns that make the answer
CREATE TABLE pages AS
  SELECT i AS id, CASE WHEN i % 3 > 0 THEN 'name ' || i % 4 END AS name, DATE '2026-01-01' + i::INTEGER AS day,
         i % 2 = 0 AS even, i / 4 AS ratio, (i * 1.25)::DECIMAL(9, 2) AS price, TIMESTAMP '2026-01-01' + to_hours(i) AS moment,
         md5(i::VARCHAR)::UUID AS u
  FROM range(30) t(i);
CREATE ROUTE pages_keys GET '/pages/keys' PAGINATE BY name DESC, even, day, u, id LIMIT 2 MAX 100
  AS SELECT * FROM pages WHERE id >= $from::INTEGER;
CREATE ROUTE pages_csv GET '/pages/csv' FORMAT csv PAGINATE BY ratio DESC, price, moment LIMIT 3 AS SELECT ratio, price, moment FROM pages;
CREATE ROUTE cache_plain GET '/cache/plain' CACHE AS SELECT id, name FROM pages WHERE id < $n::INTEGER;
CREATE ROUTE cache_pages GET '/cache/pages' CACHE TTL '1s' PAGINATE BY id LIMIT 4 AS SELECT id, $q::VARCHAR AS q FROM pages;
CREATE ROUTE out_control GET '/out/control'
  AS SELECT 200 + abs(hash($s::VARCHAR) % 300)::INTEGER AS response_status, {'X-Echo': $v::VARCHAR, 'ETag': $e::VARCHAR} AS response_headers, 1 AS n;
CREATE ROUTE out_stream GET '/stream/out' WITH (stream := true) AS SELECT id, $q::VARCHAR AS q FROM items;
CREATE ROUTE out_sse GET '/stream/events' FORMAT sse AS SELECT id, $q::VARCHAR AS event, $q::VARCHAR AS data FROM items WHERE id < 3;
CREATE ROUTE out_object GET '/out/object/:id' ENVELOPE object EMPTY STATUS 404 AS SELECT * FROM pages WHERE id = $id::INTEGER;
CREATE ROUTE out_returns GET '/out/returns' RETURNS (q VARCHAR, n INTEGER) AS SELECT $q::VARCHAR AS q, length($q::VARCHAR)::INTEGER AS n;

-- More ways to sign in. The password is ada:ada, the signature that of the body.
CREATE TABLE staff (name VARCHAR, hash VARCHAR, role VARCHAR);
INSERT INTO staff VALUES ('ada', quackapi_hash_password('ada'), 'admin'), ('bob', quackapi_hash_password('bob'), NULL);
CREATE AUTH staff AS BASIC (SELECT hash, role FROM staff WHERE name = $username);
CREATE ROUTE auth_basic GET '/auth/basic' REQUIRE staff AS SELECT $claims_sub AS sub, $claims_role AS role;
CREATE AUTH anywhere AS API_KEY (HEADER 'X-Key', QUERY 'key', COOKIE 'key');
SELECT * FROM quackapi_add_api_key('anywhere', 'fuzz-key', 'bob');
CREATE ROUTE auth_optional GET '/auth/optional' REQUIRE anywhere OPTIONAL AS SELECT $claims_sub AS sub;
CREATE AUTH hub AS HMAC (STYLE github, SECRET 'fuzz-secret');
CREATE AUTH stripe AS HMAC (STYLE stripe, SECRET 'fuzz-secret');
CREATE AUTH standard AS HMAC (STYLE standard, SECRET 'whsec_MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg5MDE=');
CREATE AUTH slack AS HMAC (STYLE slack, SECRET 'fuzz-secret');
CREATE ROUTE hook_hub POST '/hook/hub' REQUIRE hub AS SELECT $claims_sub AS sub, length($body::VARCHAR) AS n;
CREATE ROUTE hook_stripe POST '/hook/stripe' REQUIRE stripe AS SELECT $claims_webhook_timestamp AS t;
CREATE ROUTE hook_standard POST '/hook/standard' REQUIRE standard AS SELECT $claims_webhook_id AS id;
CREATE ROUTE hook_slack POST '/hook/slack' REQUIRE slack AS SELECT $claims_webhook_timestamp AS t;
-- Nothing answers at the provider, so this reaches the start, the callback and its cookies only.
CREATE AUTH browser AS JWT (SECRET 'fuzz-secret-for-the-browser', COOKIE 'session');
CREATE LOGIN sso AT '/login' (ISSUER 'http://127.0.0.1:9', CLIENT_ID 'fuzz', CLIENT_SECRET 'x',
  CALLBACK 'http://127.0.0.1:8000/login/callback', SESSION browser);
CREATE ROUTE auth_session GET '/auth/session' REQUIRE browser OPTIONAL AS SELECT $claims_sub AS sub;

-- Policies: the caller's claims are part of the query
CREATE TABLE orders (id INTEGER PRIMARY KEY, owner VARCHAR, card VARCHAR, total DECIMAL(9, 2));
INSERT INTO orders SELECT i, CASE i % 2 WHEN 0 THEN 'alice' ELSE 'bob' END, 'card ' || i, i FROM range(20) t(i);
CREATE ROW ACCESS POLICY own AS (owner VARCHAR) RETURNS BOOLEAN USING (owner = $claims_sub);
CREATE MASKING POLICY hide ON VARCHAR USING (CASE WHEN $claims_role = 'admin' THEN val ELSE '***' END);
ALTER TABLE orders ADD ROW ACCESS POLICY own ON (owner);
ALTER TABLE orders MODIFY COLUMN card SET MASKING POLICY hide;
CREATE API FOR TABLE orders AT '/orders' REQUIRE jwt;

-- Assistants
CREATE ROUTE tool_get GET '/tool/:id' ENVELOPE object EMPTY STATUS 404 MCP TOOL 'One item'
  PARAM id INTEGER GE 0 PARAM note VARCHAR DEFAULT NULL PARAM x_token HEADER DEFAULT NULL
  AS SELECT id, name, $note AS note, $x_token::VARCHAR AS token FROM items WHERE id = $id;
CREATE ROUTE tool_body POST '/tool' MCP TOOL 'Typed body' BODY TYPE '{"a":"INTEGER","b":["DATE"]}' AS SELECT $body AS body;

-- Middleware that runs before a stream
CREATE STREAM mw_stream GET '/stream/{q}' GROUP mw AS SELECT $q AS q, id FROM items WHERE id > 17;

-- One's own errors
CREATE ERROR HANDLER FOR 404 AS
  SELECT 'No ' || $path AS html WHERE $accept LIKE '%text/html%';
CREATE ERROR HANDLER FOR 405 AS
  SELECT $status AS code, $detail AS why, $method AS method, $path AS path, $route AS route, {'X-Path': $path} AS response_headers;

-- What these change is put back after each input that has /state/ in it: see ResetState in the fuzzer.
CREATE SCHEMA reset;
CREATE TABLE reset.rows AS SELECT * FROM (
  SELECT i::INTEGER AS id, 'title ' || i AS title, DATE '2026-01-01' + i::INTEGER AS day, (i / 2)::DECIMAL(12, 3) AS price,
         'happy'::mood AS feel, ['a', 'b'] AS tags, {'a': i::INTEGER, 'b': [1.5]} AS spec, MAP {'k': i::INTEGER} AS props,
         '{"n": 1}'::JSON AS extra, 'x'::BLOB AS bytes, INTERVAL 1 DAY AS iv, i % 2 = 0 AS ok, [1, 2]::INTEGER[2] AS xy
  FROM range(5) t(i));
CREATE TABLE rows (id INTEGER PRIMARY KEY, title VARCHAR NOT NULL, day DATE DEFAULT DATE '2026-02-03', price DECIMAL(12, 3),
  feel mood DEFAULT 'happy', tags VARCHAR[], spec STRUCT(a INTEGER, b DOUBLE[]), props MAP(VARCHAR, INTEGER), extra JSON,
  bytes BLOB, iv INTERVAL, ok BOOLEAN, xy INTEGER[2], CHECK (length(title) < 1000));
CREATE TABLE lines (id INTEGER PRIMARY KEY, row_id INTEGER, ns TIMESTAMP_NS, big HUGEINT, u UUID, tz TIMESTAMPTZ);
CREATE TABLE done (n INTEGER);
CREATE API FOR TABLE rows AT '/state/rows' WRITABLE;
CREATE GRAPHQL RELATION row ON lines (row_id) REFERENCES rows (id) INVERSE lines;
CREATE GRAPHQL ROUTE state_api POST '/state/gql' FROM rows WRITABLE, lines WRITABLE;
CREATE ROUTE state_script POST '/state/script' AS $$
  INSERT INTO done VALUES ($n::INTEGER);
  UPDATE done SET n = coalesce(n, 0);
  SELECT count(*) AS n FROM done;
$$;
CREATE ROUTE state_once POST '/state/once' IDEMPOTENT (shared_keys = true) AS INSERT INTO done VALUES ($n::INTEGER) RETURNING n;
CREATE ROUTE state_job POST '/state/job' ASYNC (keep = '1s') PARAM n INTEGER GE 0 AS SELECT $n AS n, $q::VARCHAR AS q;
