-- The tests and servers for the richer data, in the shape setup.sql declares its own. Load this before setup.sql, which adds them to its lists.
-- duckdb and postgres serve seed_rich.sql. Two backends exist only here:
--   duckdb writable  each server owns a fresh DuckDB file, seed_writable.sql. One process, because processes cannot share a file they write.
--   duckdb big       seed_big.sql, with 512 MB of memory for the whole server including what the kernel caches for it.

CREATE OR REPLACE VIEW data_servers AS
SELECT UNNEST([
    {server: 'quackapi', backend: 'duckdb writable', port: 8500, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, memory: NULL, route_files: ['quackapi_writable.sql']},
    {server: 'quackapi candidate', backend: 'duckdb writable', port: 8501, against: 'fastapi', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, memory: NULL, route_files: ['quackapi_writable.sql']},
    {server: 'fastapi', backend: 'duckdb writable', port: 8502, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 1, threads: 32, memory: NULL, route_files: []},
    {server: 'quackapi', backend: 'duckdb big', port: 8700, against: 'fastapi', bin: getenv('QUACKAPI_BIN'), processes: 1, threads: 32, memory: '256MB', route_files: ['quackapi_big.sql']},
    {server: 'quackapi candidate', backend: 'duckdb big', port: 8701, against: 'fastapi', bin: getenv('CANDIDATE_BIN'), processes: 1, threads: 32, memory: '256MB', route_files: ['quackapi_big.sql']},
    {server: 'fastapi', backend: 'duckdb big', port: 8702, against: 'fastapi', bin: getenv('PYTHON_BIN'), processes: 2, threads: 16, memory: '128MB', route_files: []}
], recursive := true);

-- `during` is a second load, {method, target, body, connections, rate}, that runs beside the measured one.
-- `before_load` is a shell command run before the warmup: the big table starts with nothing cached, whichever server went first.
-- The tests that insert or delete put the table back first, so every repeat does the same work.
-- The skewed pattern picks each length of id equally often, so ids 1 to 9 get as many requests as ids 1,000,000 to 9,999,999.
-- That is Zipf's law with exponent 1.
CREATE OR REPLACE VIEW data_tests AS
SELECT UNNEST([
    {test: 'every type', area: 'data', target: '/accounts\?after=[1-4][0-9]{3}', sample: '/accounts?after=1&n=1000'},
    {test: 'every type with NULLs', area: 'data', target: '/accounts\?after=[5-9][0-9]{3}', sample: '/accounts?after=5001&n=1000'},
    {test: '50 columns', area: 'data', target: '/wide\?after=[1-9][0-9]{3}', sample: '/wide?after=1'},
    {test: 'hard text', area: 'data', target: '/texts\?after=[1-9][0-9]{2}', sample: '/texts?after=1&n=1000'},
    {test: 'filtered search', area: 'data', target: '/order-search\?region=(north|south|east|west)&min_amount=[1-9][0-9]{3}', sample: '/order-search?region=east&min_amount=5000&n=1000'},
    {test: 'search without filters', area: 'data', kind: 'answer', sample: '/order-search'},
    {test: 'join 20', area: 'data', target: '/order-details\?after=[1-8][0-9]{4}', sample: '/order-details?after=5&n=1000'},
    {test: 'join 100k', area: 'data', target: '/tiers\?min_quantity=[0-9]', sample: '/tiers?min_quantity=3'},
    {test: 'response 120 B', area: 'large answers', target: '/export\?n=1', sample: '/export?n=1'},
    {test: 'response 1 KB', area: 'large answers', target: '/export\?n=10', sample: '/export?n=10'},
    {test: 'response 12 KB', area: 'large answers', target: '/export\?n=100', sample: '/export?n=100'},
    {test: 'response 120 KB', area: 'large answers', target: '/export\?n=1000', sample: '/export?n=1000'},
    {test: 'response 1 MB', area: 'large answers', target: '/export\?n=10000', sample: '/export?n=10000'},
    {test: 'response 12 MB', area: 'large answers', target: '/export\?n=100000', sample: '/export?n=100000', connections: [4]},
    {test: 'lookup during a report', area: 'data', target: '/world/[1-9][0-9]{0,3}', sample: '/world/7', during: {method: 'GET', target: '/tiers', connections: 2}},
    {test: 'emoji up to the length limit', area: 'errors', kind: 'answer', sample: '/items', body: concat('{"name":"', repeat('😀', 32), '","price":1,"quantity":1}'), expected: '201', backends: ['duckdb']},
    {test: 'emoji over the length limit', area: 'errors', kind: 'answer', sample: '/items', body: concat('{"name":"', repeat('😀', 33), '","price":1,"quantity":1}'), expected: '422', backends: ['duckdb']},
    {test: 'escapes in a body', area: 'bodies', kind: 'answer', sample: '/items', body: '{"name":"\ud83d\ude00 \u0001 \u2028 \"q\" \\ a\u0000b","price":1,"quantity":1}', expected: '201', backends: ['duckdb']},
    {test: 'empty page', area: 'data', kind: 'answer', sample: '/orders?after=999999'},
    {test: 'nested values', area: 'data', target: '/customers\?after=[1-4][0-9]{3}', sample: '/customers?after=1&n=1000', backends: ['duckdb']},
    {test: 'vectors', area: 'data', target: '/vectors\?after=[1-9][0-9]{2}', sample: '/vectors?after=1&n=1000', backends: ['duckdb']},
    {test: 'insert a row', area: 'writes', method: 'POST', target: '/stock-moves', sample: '/stock-moves', body: '{"stock_id":5,"change":-3}', expected: '201', backends: ['duckdb writable'], before_load: 'curl -s -o /dev/null -X DELETE $url/stock-moves'},
    {test: 'insert 1000 rows', area: 'writes', method: 'POST', target: '/stock-moves/batch', sample: '/stock-moves/batch', expected: '201', backends: ['duckdb writable'], before_load: 'curl -s -o /dev/null -X DELETE $url/stock-moves',
     body: to_json({moves: list_transform(range(1, 1001), lambda i: {stock_id: i, change: i % 7 - 3})})::VARCHAR},
    {test: 'update a row', area: 'writes', method: 'PUT', target: '/stock/[1-9][0-9]{5}', sample: '/stock/9', body: '{"quantity":5}', backends: ['duckdb writable']},
    {test: 'update 5 hot rows', area: 'writes', method: 'PUT', target: '/stock/[1-5]', sample: '/stock/5', body: '{"quantity":5}', backends: ['duckdb writable']},
    {test: 'delete a row', area: 'writes', method: 'DELETE', target: '/stock/1[0-9]{6}', sample: '/stock/2000000', expected: '204', backends: ['duckdb writable'], before_load: 'curl -s -o /dev/null -X POST $url/stock/refill'},
    {test: 'lookup, nothing writing', area: 'writes', target: '/stock/[1-9][0-9]{5}', sample: '/stock/77', backends: ['duckdb writable']},
    {test: 'lookup during 200 writes/s', area: 'writes', target: '/stock/[1-9][0-9]{5}', sample: '/stock/77', backends: ['duckdb writable'],
     during: {method: 'PUT', target: '/stock/[1-9][0-9]{5}', body: '{"quantity":5}', connections: 4, rate: 200}},
    {test: 'update a missing row', area: 'writes', kind: 'answer', method: 'PUT', sample: '/stock/9000000', body: '{"quantity":5}', expected: '404', backends: ['duckdb writable']},
    {test: 'bad row in a batch', area: 'errors', kind: 'answer', method: 'POST', sample: '/stock-moves/batch', body: '{"moves":[{"stock_id":1,"change":1},{"stock_id":"x","change":1}]}', expected: '422', backends: ['duckdb writable']},
    {test: 'lookup in 10 million rows', area: 'larger than memory', target: '/events/[1-9][0-9]{6}', sample: '/events/7777777', backends: ['duckdb big'], before_load: 'echo 1 > /proc/sys/vm/drop_caches'},
    {test: 'skewed lookup in 10 million rows', area: 'larger than memory', target: '/events/([1-9]|[1-9][0-9]|[1-9][0-9]{2}|[1-9][0-9]{3}|[1-9][0-9]{4}|[1-9][0-9]{5}|[1-9][0-9]{6})', sample: '/events/1',
     backends: ['duckdb big'], before_load: 'echo 1 > /proc/sys/vm/drop_caches'}
], max_depth := 2);
