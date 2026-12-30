-- Servers and tests for routes that call another service and wait: many calls at once, and a gateway in front of an LLM.
-- setup.sql adds both views to its own. The other service is upstream.py on port 9790, on the runner's core. Its delays are fixed (50, 20 and 200 ms),
-- so the ratio shows what each server adds, and with many clients how many waiting requests it can hold.
--   upstream         calls and answers. FastAPI has two processes.
--   upstream logged  also writes every answer of the LLM to a DuckDB file before it replies. FastAPI has one process, because processes cannot share the file.
-- A waiting handler holds a quackapi worker, so there are as many workers as clients. The calls of one fan-out run on DuckDB's async_threads,
-- whose default of 16 would limit all requests together to about 16 waiting calls.

CREATE OR REPLACE VIEW upstream_servers AS
WITH declared AS (
    SELECT UNNEST([
        {server: 'quackapi', title: 'Quackapi', role: 'subject', backend: 'upstream', port: 9700, bin: getenv('QUACKAPI_BIN'), extension: getenv('LOAD_QUACKAPI'), label: getenv('QUACKAPI_LABEL'), processes: 1},
        {server: 'quackapi candidate', title: 'Quackapi, new build', role: 'candidate', backend: 'upstream', port: 9701, bin: CASE WHEN concat(getenv('CANDIDATE_BIN'), getenv('LOAD_CANDIDATE')) <> '' THEN coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')) END, extension: getenv('LOAD_CANDIDATE'), label: getenv('CANDIDATE_LABEL'), processes: 1},
        {server: 'fastapi', title: 'FastAPI', role: 'baseline', backend: 'upstream', port: 9702, bin: getenv('PYTHON_BIN'), extension: NULL, label: NULL, processes: 2},
        {server: 'quackapi', title: 'Quackapi', role: 'subject', backend: 'upstream logged', port: 9710, bin: getenv('QUACKAPI_BIN'), extension: getenv('LOAD_QUACKAPI'), label: getenv('QUACKAPI_LABEL'), processes: 1},
        {server: 'quackapi candidate', title: 'Quackapi, new build', role: 'candidate', backend: 'upstream logged', port: 9711, bin: CASE WHEN concat(getenv('CANDIDATE_BIN'), getenv('LOAD_CANDIDATE')) <> '' THEN coalesce(nullif(getenv('CANDIDATE_BIN'), ''), getenv('QUACKAPI_BIN')) END, extension: getenv('LOAD_CANDIDATE'), label: getenv('CANDIDATE_LABEL'), processes: 1},
        {server: 'fastapi', title: 'FastAPI', role: 'baseline', backend: 'upstream logged', port: 9712, bin: getenv('PYTHON_BIN'), extension: NULL, label: NULL, processes: 1}
    ], recursive := true)
), placed AS (
    SELECT * REPLACE (coalesce(nullif(extension, ''), 'quackapi') AS extension), 'fastapi' AS against, 256 AS threads, '/ready' AS ready_path,
           backend = 'upstream logged' AS logged, concat(state_path(backend, server), '.duckdb') AS log_file
    FROM declared WHERE bin <> ''
)
SELECT * EXCLUDE (extension, logged, log_file, processes, threads), processes, CASE role WHEN 'baseline' THEN 1 ELSE threads END AS threads,
       concat('sh upstream.sh 9790 > /dev/null', CASE WHEN logged THEN concat('; rm -f ', log_file, '*') END) AS prepare,
       CASE role WHEN 'baseline' THEN concat_ws(' ', 'env', 'LOG_DB=' || CASE WHEN logged THEN log_file END, bin, '-m uvicorn fastapi_upstream:app --host 127.0.0.1 --no-access-log --log-level warning --port', port, '--workers', processes)
       ELSE concat(bin, ' -unsigned -batch -no-agent -init /dev/null :memory: -cmd "LOAD ', extension, '" -cmd "SET threads = 1" -cmd "SET async_threads = ', threads, '"',
                   CASE WHEN logged THEN concat(' -cmd "ATTACH ''', log_file, ''' AS bench" -f quackapi_upstream_logged.sql') ELSE ' -f quackapi_upstream.sql' END,
                   ' -c "FROM quackapi_serve(', port, ', worker_threads := ', threads, ', access_log := false, block := true)"') END AS start_command,
       CASE role WHEN 'baseline' THEN concat(bin, ' -c "import fastapi, aiohttp, duckdb; print(''fastapi'', fastapi.__version__ + '', aiohttp'', aiohttp.__version__ + '', duckdb'', duckdb.__version__)"')
       ELSE concat(bin, ' -unsigned -no-agent -batch -init /dev/null -noheader -list -cmd "LOAD ', extension, '" -c "SELECT concat(''quackapi '', extension_version, '', duckdb '', version()) FROM duckdb_extensions() WHERE extension_name = ''quackapi''"') END AS version_command
FROM placed;

CREATE OR REPLACE VIEW upstream_tests AS
SELECT * REPLACE (CASE WHEN starts_with(target, '/llm/') THEN coalesce(body, '{"model":"mock","prompt":"What is a B-tree?"}') ELSE body END AS body, coalesce(backends, ['upstream']) AS backends),
       'other services' AS area
FROM (SELECT UNNEST([
    {test: 'fan-out to 10', target: '/fanout', connections: [1, 32, 128]},
    {test: 'fan-out to 50', target: '/fanout\?n=50', sample: '/fanout?n=50', connections: [4]},
    {test: 'LLM embedding', target: '/llm/embed', connections: [32, 256], backends: ['upstream', 'upstream logged']},
    {test: 'LLM answer', target: '/llm/ask', connections: [32, 256], backends: ['upstream', 'upstream logged']},
    {test: 'LLM embedding 200/s', target: '/llm/embed', connections: [64], rate: 200},
    {test: 'fan-out too wide', kind: 'answer', sample: '/fanout?n=65', expected: '422'},
    {test: 'LLM without a prompt', kind: 'answer', target: '/llm/ask', body: '{"model":"mock"}', expected: '422'},
    {test: 'LLM that fails', kind: 'answer', target: '/llm/ask', body: '{"model":"broken","prompt":"What is a B-tree?"}', expected: '502', backends: ['upstream', 'upstream logged']},
    -- What was logged, read back: 40 answers, 8 at a time, and one failed call that must leave nothing.
    {test: 'LLM calls are logged', kind: 'answer', sample: '/llm/log', backends: ['upstream logged'],
     before_load: concat('curl -s -o /dev/null -X DELETE $url/llm/log; json="Content-Type: application/json"; ',
        'seq 40 | xargs -P 8 -I{} curl -s -o /dev/null -H "$json" -d ''{"model":"mock","prompt":"Question {}"}'' $url/llm/embed; ',
        'curl -s -o /dev/null -H "$json" -d ''{"model":"broken","prompt":"Lost"}'' $url/llm/ask')}
], recursive := true));
