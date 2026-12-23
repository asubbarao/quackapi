-- The awkward half of the data set: every type, NULLs, nested values, many columns, hard text, and a table to join.
-- Deterministic like seed.sql, which it follows: hash() stands in for random(), so every machine builds the same rows.
-- Usage: duckdb bench.duckdb -f seed.sql -f seed_rich.sql

-- One column of every type. Ids 1 to 5 hold extreme values, up to 5000 nothing is NULL, and after that a third of every column is.
CREATE OR REPLACE TABLE accounts AS
WITH extremes AS (
    SELECT UNNEST([
        {id: 1, active: true, visits: 9223372036854775807, ledger: 99999999999999999999999999999999999999::HUGEINT, balance: 99999999999999.9999::DECIMAL(18, 4), score: 1.7976931348623157e308::DOUBLE,
         opened: DATE '9999-12-31', updated_at: TIMESTAMP '9999-12-31 23:59:59.999999', seen_at: TIMESTAMPTZ '9999-12-31 23:59:59.999999+00', alarm: TIME '23:59:59.999999', label: 'largest'},
        {id: 2, active: false, visits: -9223372036854775807, ledger: -99999999999999999999999999999999999999::HUGEINT, balance: -99999999999999.9999::DECIMAL(18, 4), score: -1.7976931348623157e308::DOUBLE,
         opened: DATE '0001-01-01', updated_at: TIMESTAMP '0001-01-01 00:00:00', seen_at: TIMESTAMPTZ '0001-01-01 00:00:00+00', alarm: TIME '00:00:00', label: 'smallest'},
        {id: 3, active: false, visits: 0, ledger: 0::HUGEINT, balance: 0::DECIMAL(18, 4), score: 0::DOUBLE,
         opened: DATE '1970-01-01', updated_at: TIMESTAMP '1970-01-01 00:00:00', seen_at: TIMESTAMPTZ '1970-01-01 00:00:00+00', alarm: TIME '12:00:00', label: ''},
        {id: 4, active: true, visits: 9007199254740993, ledger: 9007199254740993::HUGEINT, balance: 0.0001::DECIMAL(18, 4), score: 1e-10::DOUBLE,      -- 2^53 + 1, the first integer a double cannot hold
         opened: DATE '2024-02-29', updated_at: TIMESTAMP '2024-02-29 12:30:00.5', seen_at: TIMESTAMPTZ '2024-02-29 12:30:00.5+05:30', alarm: TIME '12:30:00.5', label: 'a leap day in another time zone'},
        {id: 5, active: true, visits: -1, ledger: -1::HUGEINT, balance: -0.5::DECIMAL(18, 4), score: 'nan'::DOUBLE,                                   -- JSON has no NaN
         opened: DATE '1969-12-31', updated_at: TIMESTAMP '1969-12-31 23:59:59.000001', seen_at: TIMESTAMPTZ '1969-12-31 23:59:59.000001+00', alarm: TIME '00:00:00.000001', label: 'not a number'}
    ], recursive := true)
), ordinary AS (
    SELECT range::INTEGER AS id, hash(range, 'active') % 2 = 0 AS active, (hash(range, 'visits') // 2)::BIGINT AS visits,
           hash(range, 'ledger')::HUGEINT * 1000000007 AS ledger, (((hash(range, 'balance') % 2000000000)::DECIMAL(10, 0) - 1000000000) * 0.0001)::DECIMAL(18, 4) AS balance,
           (hash(range, 'score') % 100000000)::DOUBLE / 1000 AS score, DATE '2000-01-01' + (hash(range, 'opened') % 9000)::INTEGER AS opened,
           make_timestamp((hash(range, 'updated') % 1700000000000000)::BIGINT) AS updated_at,
           to_timestamp((hash(range, 'seen') % 1700000000)::BIGINT) AS seen_at,
           TIME '00:00:00' + to_microseconds((hash(range, 'alarm') % 86400000000)::BIGINT) AS alarm, concat('Account ', range) AS label
    FROM range(6, 10001)
), filled AS (
    SELECT *, md5(id::VARCHAR)::UUID AS token, unhex(md5(concat('avatar ', id))) AS avatar
    FROM (FROM extremes UNION ALL BY NAME FROM ordinary)
)
SELECT id, CASE WHEN id > 5000 AND hash(id, 'null active') % 3 = 0 THEN NULL ELSE active END AS active,
       CASE WHEN id > 5000 AND hash(id, 'null visits') % 3 = 0 THEN NULL ELSE visits END AS visits,
       CASE WHEN id > 5000 AND hash(id, 'null ledger') % 3 = 0 THEN NULL ELSE ledger END AS ledger,
       CASE WHEN id > 5000 AND hash(id, 'null balance') % 3 = 0 THEN NULL ELSE balance END AS balance,
       CASE WHEN id > 5000 AND hash(id, 'null score') % 3 = 0 THEN NULL ELSE score END AS score,
       CASE WHEN id > 5000 AND hash(id, 'null opened') % 3 = 0 THEN NULL ELSE opened END AS opened,
       CASE WHEN id > 5000 AND hash(id, 'null updated') % 3 = 0 THEN NULL ELSE updated_at END AS updated_at,
       CASE WHEN id > 5000 AND hash(id, 'null seen') % 3 = 0 THEN NULL ELSE seen_at END AS seen_at,
       CASE WHEN id > 5000 AND hash(id, 'null alarm') % 3 = 0 THEN NULL ELSE alarm END AS alarm,
       CASE WHEN id > 5000 AND hash(id, 'null token') % 3 = 0 THEN NULL ELSE token END AS token,
       CASE WHEN id > 5000 AND hash(id, 'null avatar') % 3 = 0 THEN NULL ELSE avatar END AS avatar,
       CASE WHEN id > 5000 AND hash(id, 'null label') % 3 = 0 THEN NULL ELSE label END AS label
FROM filled ORDER BY id;

-- Nested values, and the other side of the join: every orders.customer is one customers.name. Lists hold 0 to 7 entries.
CREATE OR REPLACE TABLE customers AS
SELECT range::INTEGER AS id, concat('customer-', range - 1) AS name, ['free', 'basic', 'pro', 'enterprise'][(hash(range, 'tier') % 4 + 1)::INTEGER]::ENUM ('free', 'basic', 'pro', 'enterprise') AS tier,
       {street: concat(hash(range, 'street') % 200 + 1, ' Rue de l''Église'), city: ['Montréal', 'Oslo', '東京', 'São Paulo'][(hash(range, 'city') % 4 + 1)::INTEGER],
        location: {lat: (hash(range, 'lat') % 180000)::DOUBLE / 1000 - 90, lon: (hash(range, 'lon') % 360000)::DOUBLE / 1000 - 180}} AS address,
       list_transform(range((hash(range, 'tags') % 8)::BIGINT), lambda i: concat('tag-', hash(range, i) % 50)) AS tags,
       map_from_entries([{k: 'language', v: ['en', 'fr', 'ja'][(hash(range, 'language') % 3 + 1)::INTEGER]}, {k: 'theme "dark"', v: ['on', NULL][(hash(range, 'theme') % 2 + 1)::INTEGER]}]) AS preferences,
       list_transform(range((hash(range, 'visits') % 8)::BIGINT), lambda i: {seen_at: make_timestamp((hash(range, i, 'at') % 1700000000000000)::BIGINT), page: concat('/p/', hash(range, i, 'page') % 100)}) AS visits,
       to_json({plan: {seats: (hash(range, 'seats') % 100)::INTEGER, trial: hash(range, 'trial') % 2 = 0}, limits: [1, 2.5, NULL], note: 'a "quoted" word'}) AS settings
FROM range(1, 5001);

-- 50 columns: id, then 16 whole numbers (n03, n06, ...), 17 fractions (x01, x04, ...) and 16 texts (t02, t05, ...).
-- The cells are a table for a moment because PIVOT looks up its column names before the query runs.
CREATE OR REPLACE TEMP TABLE wide_cells AS
SELECT row_id::INTEGER AS id, concat(['x', 't', 'n'][(column_no - 1) % 3 + 1], lpad(column_no::VARCHAR, 2, '0')) AS name, name[1] AS kind, hash(row_id, column_no) % 1000000 AS value
FROM range(1, 10001) AS r(row_id) CROSS JOIN range(1, 50) AS c(column_no);

CREATE OR REPLACE TABLE wide AS
WITH whole AS (
    PIVOT (SELECT id, name, value::INTEGER AS value FROM wide_cells WHERE kind = 'n') ON name USING first(value)
), fractions AS (
    PIVOT (SELECT id, name, value::DOUBLE / 100 AS value FROM wide_cells WHERE kind = 'x') ON name USING first(value)
), words AS (
    PIVOT (SELECT id, name, concat('value ', value) AS value FROM wide_cells WHERE kind = 't') ON name USING first(value)
)
SELECT * FROM whole JOIN fractions USING (id) JOIN words USING (id) ORDER BY id;

-- Text that breaks naive encoders. Each kind is repeated to a length between a few bytes and about 16 KB.
CREATE OR REPLACE TABLE texts AS
WITH kinds AS (
    SELECT UNNEST([
        {kind: 'plain', piece: 'The quick brown fox jumps over the lazy dog. '},
        {kind: 'quotes', piece: 'C:\new\table says "hi" / it''s </script><!-- & '},
        {kind: 'control', piece: E'tab\tline\nreturn\rbell\x07escape\x1bunit\x1fdelete\x7f '},
        {kind: 'emoji', piece: '😀👩‍👩‍👧‍👦🇫🇷👍🏽 '},
        {kind: 'right to left', piece: 'שלום עולם مرحبا بالعالم '},
        {kind: 'combining', piece: 'é é ñ ñ Z͑ͫ̓ͪ̂ͫ̽͏̴̙̤̞͉͚̯̞̠͍A̴̵̜̰͔ͫ͗͢ '},
        {kind: 'wide characters', piece: '東京都庁 한국어 中文字符 '},
        {kind: 'separators', piece: E'line\u2028paragraph\u2029no-break\u00a0zero\u200bwidth\ufeffmark '}
    ], recursive := true)
), numbered AS (
    SELECT row_number() OVER (ORDER BY copy, kind)::INTEGER AS id, kind, repeat(piece, (1 + hash(copy, kind) % (1 << (copy % 9)::INTEGER))::BIGINT) AS body
    FROM kinds CROSS JOIN range(125) AS c(copy)
)
SELECT id, kind, body, length(body)::INTEGER AS characters, strlen(body)::INTEGER AS bytes FROM numbered ORDER BY id;

-- Lists of numbers with all their digits, the shape of a search index: writing them is half the work of answering.
-- They stay between 0.001 and 1.001, because below 0.0001 the two servers spell the same number differently (8e-05 and 0.00008).
CREATE OR REPLACE TABLE vectors AS
SELECT range::INTEGER AS id, list_transform(range(384), lambda i: hash(range, i)::DOUBLE / 18446744073709551616 + 0.001) AS embedding FROM range(1, 1001);

ALTER TABLE accounts ADD PRIMARY KEY (id);
ALTER TABLE customers ADD PRIMARY KEY (id);
CREATE UNIQUE INDEX customers_name ON customers (name);
ALTER TABLE wide ADD PRIMARY KEY (id);
ALTER TABLE texts ADD PRIMARY KEY (id);
ALTER TABLE vectors ADD PRIMARY KEY (id);
CHECKPOINT;
