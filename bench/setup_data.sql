-- The tests and servers for the richer data, in the shape setup.sql declares its own. setup.sql reads this file and adds them to its lists.
-- duckdb and postgres serve seed_rich.sql. These backends exist only here:
--   duckdb writable  each server owns a fresh DuckDB file, seed_writable.sql. One process, because processes cannot share a file they write.
--   duckdb big       seed_big.sql, with 512 MB of memory for the whole server including what the kernel caches for it.
--   sqlite           the same tables in a SQLite file. FastAPI reads it with Python's sqlite3, quackapi through DuckDB's sqlite extension.
--   sqlite writable  each server owns a fresh SQLite file. FastAPI has two processes, because SQLite lets processes share a file.
--   mysql            the same tables in MySQL. FastAPI uses asyncmy, quackapi DuckDB's mysql extension. Reads only.
--   parquet          the DuckDB routes over views of Parquet files, on both sides.

CREATE OR REPLACE VIEW data_servers AS
SELECT UNNEST([
    {server: 'quackapi', backend: 'duckdb writable', port: 8500, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, memory: NULL, route_files: ['quackapi_writable.sql']},
    {server: 'quackapi candidate', backend: 'duckdb writable', port: 8501, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 32, memory: NULL, route_files: ['quackapi_writable.sql']},
    {server: 'fastapi', backend: 'duckdb writable', port: 8502, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 1, threads: 32, memory: NULL, route_files: []},
    {server: 'quackapi', backend: 'duckdb big', port: 8700, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, memory: '256MB', route_files: ['quackapi_big.sql']},
    {server: 'quackapi candidate', backend: 'duckdb big', port: 8701, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 32, memory: '256MB', route_files: ['quackapi_big.sql']},
    {server: 'fastapi', backend: 'duckdb big', port: 8702, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, memory: '128MB', route_files: []},
    {server: 'quackapi', backend: 'sqlite', port: 8900, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 8, memory: NULL, route_files: ['generated_sqlite.sql', 'quackapi_data_sqlite.sql']},
    {server: 'quackapi candidate', backend: 'sqlite', port: 8901, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 8, memory: NULL, route_files: ['generated_sqlite.sql', 'quackapi_data_sqlite.sql']},
    {server: 'fastapi', backend: 'sqlite', port: 8902, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 8, memory: NULL, route_files: []},
    {server: 'quackapi', backend: 'sqlite writable', port: 9100, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 8, memory: NULL, route_files: ['quackapi_writable_sqlite.sql']},
    {server: 'quackapi candidate', backend: 'sqlite writable', port: 9101, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 8, memory: NULL, route_files: ['quackapi_writable_sqlite.sql']},
    {server: 'fastapi', backend: 'sqlite writable', port: 9102, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 8, memory: NULL, route_files: []},
    {server: 'quackapi', backend: 'mysql', port: 9500, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, memory: NULL, route_files: ['generated_mysql.sql', 'quackapi_data_mysql.sql']},
    {server: 'quackapi candidate', backend: 'mysql', port: 9501, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 32, memory: NULL, route_files: ['generated_mysql.sql', 'quackapi_data_mysql.sql']},
    {server: 'fastapi', backend: 'mysql', port: 9502, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, memory: NULL, route_files: []},
    {server: 'quackapi', backend: 'parquet', port: 9300, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 8, memory: NULL, route_files: ['generated_duckdb.sql', 'quackapi_data.sql']},
    {server: 'quackapi candidate', backend: 'parquet', port: 9301, against: 'fastapi', bin: coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')), processes: 1, threads: 8, memory: NULL, route_files: ['generated_duckdb.sql', 'quackapi_data.sql']},
    {server: 'fastapi', backend: 'parquet', port: 9302, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 8, memory: NULL, route_files: []}
], recursive := true);

-- `during` is a second load, {method, target, body, connections, rate}, that runs beside the measured one.
-- `before_load` is a shell command run before the warmup: the big table starts with nothing cached, whichever server went first.
-- The tests that insert or delete put the table back first, so every repeat does the same work.
-- The skewed pattern picks each length of id equally often, so ids 1 to 9 get as many requests as ids 1,000,000 to 9,999,999.
-- That is Zipf's law with exponent 1.
CREATE OR REPLACE VIEW data_tests AS
SELECT UNNEST([
    {test: 'every type', area: 'difficult values', target: '/accounts\?after=[1-4][0-9]{3}', sample: '/accounts?after=1&n=1000', backends: ['duckdb', 'postgres', 'parquet']},
    {test: 'every type with NULLs', area: 'difficult values', target: '/accounts\?after=[5-9][0-9]{3}', sample: '/accounts?after=5001&n=1000', backends: ['duckdb', 'postgres', 'parquet']},
    {test: '50 columns', area: 'difficult values', target: '/wide\?after=[1-9][0-9]{3}', sample: '/wide?after=1'},
    {test: 'hard text', area: 'difficult values', target: '/texts\?after=[1-9][0-9]{2}', sample: '/texts?after=1&n=1000'},
    {test: 'filtered search', area: 'work inside the database', target: '/order-search\?region=(north|south|east|west)&min_amount=[1-9][0-9]{3}', sample: '/order-search?region=east&min_amount=5000&n=1000'},
    {test: 'search without filters', area: 'difficult values', kind: 'answer', sample: '/order-search'},
    {test: 'join 20', area: 'lists and joins', target: '/order-details\?after=[1-8][0-9]{4}', sample: '/order-details?after=5&n=1000'},
    {test: 'join 100k', area: 'lists and joins', target: '/tiers\?min_quantity=[0-9]', sample: '/tiers?min_quantity=3'},
    {test: 'response 120 B', area: 'answer size', target: '/export\?n=1', sample: '/export?n=1'},
    {test: 'response 1 KB', area: 'answer size', target: '/export\?n=10', sample: '/export?n=10'},
    {test: 'response 12 KB', area: 'answer size', target: '/export\?n=100', sample: '/export?n=100'},
    {test: 'response 120 KB', area: 'answer size', target: '/export\?n=1000', sample: '/export?n=1000'},
    {test: 'response 1 MB', area: 'answer size', target: '/export\?n=10000', sample: '/export?n=10000'},
    -- One client: a few connections often all end up at one of FastAPI's two processes, and then the test compares two cores with one.
    {test: 'response 12 MB', area: 'answer size', target: '/export\?n=100000', sample: '/export?n=100000', connections: [1], load_seconds: 3},
    {test: 'lookup during a report', area: 'work inside the database', target: '/world/[1-9][0-9]{0,3}', sample: '/world/7', during: {method: 'GET', target: '/tiers', connections: 2}},
    {test: 'emoji up to the length limit', area: 'errors', kind: 'answer', sample: '/items', body: concat('{"name":"', repeat('😀', 32), '","price":1,"quantity":1}'), expected: '201', backends: ['duckdb']},
    {test: 'emoji over the length limit', area: 'errors', kind: 'answer', sample: '/items', body: concat('{"name":"', repeat('😀', 33), '","price":1,"quantity":1}'), expected: '422', backends: ['duckdb']},
    {test: 'escapes in a body', area: 'bodies', kind: 'answer', sample: '/items', body: '{"name":"\ud83d\ude00 \u0001 \u2028 \"q\" \\ a\u0000b","price":1,"quantity":1}', expected: '201', backends: ['duckdb']},
    {test: 'empty page', area: 'difficult values', kind: 'answer', sample: '/orders?after=999999'},
    {test: 'nested values', area: 'difficult values', target: '/customers\?after=[1-4][0-9]{3}', sample: '/customers?after=1&n=1000', backends: ['duckdb', 'parquet']},
    {test: 'vectors', area: 'difficult values', target: '/vectors\?after=[1-9][0-9]{2}', sample: '/vectors?after=1&n=1000', backends: ['duckdb', 'parquet']},
    {test: 'insert a row', area: 'writes', method: 'POST', target: '/stock-moves', sample: '/stock-moves', body: '{"stock_id":5,"change":-3}', expected: '201', backends: ['duckdb writable', 'sqlite writable'], before_load: 'curl -s -o /dev/null -X DELETE $url/stock-moves'},
    {test: 'insert 1000 rows', area: 'writes', method: 'POST', target: '/stock-moves/batch', sample: '/stock-moves/batch', expected: '201', backends: ['duckdb writable', 'sqlite writable'], before_load: 'curl -s -o /dev/null -X DELETE $url/stock-moves',
     body: to_json({moves: list_transform(range(1, 1001), lambda i: {stock_id: i, change: i % 7 - 3})})::VARCHAR},
    {test: 'update a row', area: 'writes', method: 'PUT', target: '/stock/[1-9][0-9]{5}', sample: '/stock/9', body: '{"quantity":5}', backends: ['duckdb writable', 'sqlite writable']},
    {test: 'update 5 hot rows', area: 'writes', method: 'PUT', target: '/stock/[1-5]', sample: '/stock/5', body: '{"quantity":5}', backends: ['duckdb writable', 'sqlite writable']},
    {test: 'delete a row', area: 'writes', method: 'DELETE', target: '/stock/1[0-9]{6}', sample: '/stock/2000000', expected: '204', backends: ['duckdb writable', 'sqlite writable'], before_load: 'curl -s -o /dev/null -X POST $url/stock/refill'},
    {test: 'lookup, nothing writing', area: 'writes', target: '/stock/[1-9][0-9]{5}', sample: '/stock/77', backends: ['duckdb writable', 'sqlite writable']},
    {test: 'lookup during 200 writes/s', area: 'writes', target: '/stock/[1-9][0-9]{5}', sample: '/stock/77', backends: ['duckdb writable', 'sqlite writable'],
     during: {method: 'PUT', target: '/stock/[1-9][0-9]{5}', body: '{"quantity":5}', connections: 4, rate: 200}},
    -- What was written, read back: 8 clients at once insert 40 times 1,000 rows and 200 single ones, and one row is deleted.
    {test: 'moves are stored', area: 'writes', kind: 'answer', sample: '/stock-moves/total', backends: ['duckdb writable', 'sqlite writable'],
     before_load: concat('curl -s -o /dev/null -X DELETE $url/stock-moves; json="Content-Type: application/json"; echo ''', to_json({moves: list_transform(range(1, 1001), lambda i: {stock_id: i, change: i % 7 - 3})}), ''' > $RESULTS_DIR/moves.json; ',
        'seq 40 | xargs -P 8 -I{} curl -s -o /dev/null -H "$json" -d @$RESULTS_DIR/moves.json $url/stock-moves/batch; ',
        'seq 200 | xargs -P 8 -I{} curl -s -o /dev/null -H "$json" -d ''{"stock_id":{},"change":2}'' $url/stock-moves')},
    {test: 'deleted row is gone', area: 'writes', kind: 'answer', sample: '/stock/1500000', expected: '404', backends: ['duckdb writable', 'sqlite writable'], before_load: 'curl -s -o /dev/null -X DELETE $url/stock/1500000'},
    {test: 'update a missing row', area: 'writes', kind: 'answer', method: 'PUT', sample: '/stock/9000000', body: '{"quantity":5}', expected: '404', backends: ['duckdb writable', 'sqlite writable']},
    {test: 'bad row in a batch', area: 'errors', kind: 'answer', method: 'POST', sample: '/stock-moves/batch', body: '{"moves":[{"stock_id":1,"change":1},{"stock_id":"x","change":1}]}', expected: '422', backends: ['duckdb writable', 'sqlite writable']},
    {test: 'lookup in 10 million rows', area: 'larger than memory', target: '/events/[1-9][0-9]{6}', sample: '/events/7777777', backends: ['duckdb big'], before_load: 'echo 1 > /proc/sys/vm/drop_caches'},
    {test: 'skewed lookup in 10 million rows', area: 'larger than memory', target: '/events/([1-9]|[1-9][0-9]|[1-9][0-9]{2}|[1-9][0-9]{3}|[1-9][0-9]{4}|[1-9][0-9]{5}|[1-9][0-9]{6})', sample: '/events/1',
     backends: ['duckdb big'], before_load: 'echo 1 > /proc/sys/vm/drop_caches'}
], max_depth := 2);
