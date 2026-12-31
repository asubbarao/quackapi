-- What the benchmark's pages say and draw about quackapi: the kinds of data, what each fix did, and the parts of a request.
-- setup.sql reads this file. The runner's docs/SETUP.md explains the views.

-- The kinds of data, in the order of the page. Backends of one family share a chart in the history.
CREATE OR REPLACE VIEW project_backends AS
SELECT UNNEST([
    {place: 1, backend: 'duckdb', title: 'DuckDB', family: 'duckdb'},
    {place: 2, backend: 'postgres', title: 'Postgres', family: 'postgres'},
    {place: 3, backend: 'mysql', title: 'MySQL', family: 'mysql'},
    {place: 4, backend: 'sqlite', title: 'SQLite', family: 'sqlite'},
    {place: 5, backend: 'parquet', title: 'Parquet', family: 'parquet'},
    {place: 6, backend: 'duckdb writable', title: 'Writable DuckDB', family: 'duckdb'},
    {place: 7, backend: 'sqlite writable', title: 'Writable SQLite', family: 'sqlite'},
    {place: 8, backend: 'duckdb big', title: 'Larger-than-memory DuckDB', family: 'duckdb'},
    {place: 9, backend: 'upstream', title: 'Other services', family: 'upstream'},
    {place: 10, backend: 'upstream logged', title: 'Other services, logged', family: 'upstream'}
], recursive := true);

-- What each change to quackapi did to its speed. A row names a run that had both builds in it, side by side: 'quackapi' without the change
-- and 'quackapi candidate' with it. `kind` is 'fix', 'setback' (a change that cost speed), 'benchmark' (the measurement changed, not quackapi)
-- or 'total' (all changes at once); `measure` is what the change was for, 'speed' or 'memory'.
CREATE OR REPLACE VIEW project_fixes AS
SELECT * REPLACE ('https://github.com/asubbarao/quackapi/pull/' || pull_request AS pull_request)
FROM (SELECT UNNEST([
    {run_id: '2026-12-23-pr101', kind: 'fix', measure: 'speed', pull_request: 101, title: 'Large bodies are read once',
     story: 'The server looked at a request body one byte at a time and copied it four times on its way into the query. Now it reads the body once. Small requests also run in one transaction instead of two.'},
    {run_id: '2026-12-24-main', kind: 'fix', measure: 'speed', pull_request: 116, title: 'No thread for a short stream, no copy of the route',
     story: 'Every event stream started a stand-in thread and ended it again. Now one starts only when no worker is free. Each request also stopped copying the whole description of its route, and limits on parameters are checked without converting the value twice. On DuckDB data the older build ran with 32 workers and the newer one with 8, which alone makes the newer one about 7% faster.'},
    {run_id: '2026-12-25-c6bb373', kind: 'fix', measure: 'speed', pull_request: 121, title: 'Postgres and MySQL connections stay open',
     story: 'After each request the connection was reset: one extra trip to Postgres, three to MySQL, often more work than the query itself. The next request now takes the connection as it is, unless something in the query could have changed it.'},
    {run_id: '2026-12-25-mysql', kind: 'benchmark', measure: 'speed', pull_request: 131, title: 'MySQL traffic is no longer compressed',
     story: 'The benchmark had compression on for Quackapi and off for FastAPI. Both now run without it.'},
    {run_id: '2026-12-25-sqlite', kind: 'fix', measure: 'speed', pull_request: 126, title: 'SQLite files stay open',
     story: 'Each request opened the SQLite file, read its whole list of tables and closed it, which was about half of the work. The file now stays open, and every request still sees the newest data.'},
    {run_id: '2026-12-25-memory', kind: 'fix', measure: 'memory', pull_request: 129, title: 'Memory goes back after large answers',
     story: 'A server that had sent large answers held on to that memory for as long as it ran. It now hands it back two seconds after the last large answer, at the same speed.'},
    {run_id: '2026-12-26-upload', kind: 'setback', measure: 'speed', pull_request: 134, title: 'A security check made uploads slower',
     story: 'A new check for protected rows copied every value of a request two more times, also when no table was protected. The benchmark caught it. On DuckDB data the older build ran with 32 workers and the newer one with 8, which alone makes the newer one about 7% faster.'},
    {run_id: '2026-12-26-upload-fix', kind: 'fix', measure: 'speed', pull_request: 139, title: 'The check skips unprotected tables',
     story: 'It now looks for a protected table first, and leaves the request alone if there is none. On DuckDB data the older build ran with 32 workers and the newer one with 8, which alone makes the newer one about 7% faster.'},
    {run_id: '2026-12-26-pg-encode', kind: 'fix', measure: 'speed', pull_request: 140, title: 'More Postgres queries keep their connection',
     story: 'A query that turned bytes into text was not on the list of harmless ones, so its connection was still reset after every request.'},
    {run_id: '2026-12-26-upload-content', kind: 'fix', measure: 'speed', pull_request: 140, title: 'Uploads are no longer copied for each field',
     story: 'DuckDB copied the whole file every time a query read something about it, even just its name. The content now travels apart from the rest. On DuckDB data the older build ran with 32 workers and the newer one with 8, which alone makes the newer one about 7% faster.'},
    {run_id: '2026-12-26-sqlite-writes', kind: 'fix', measure: 'speed', pull_request: 142, title: 'SQLite writers wait in line',
     story: 'SQLite lets one writer in at a time, and a writer that finds the door closed sleeps for longer than the write takes. Writers of one file now queue inside Quackapi, and the next one goes in at once.'},
    {run_id: '2026-12-26-engine', kind: 'benchmark', measure: 'speed', pull_request: 143, title: 'Quackapi runs in the official DuckDB',
     story: 'The benchmark ran Quackapi in a DuckDB that we had compiled, which is slower than the released one that FastAPI had. Both now use the released one, as people will. On DuckDB data the older build ran with 32 workers and the newer one with 8, which alone makes the newer one about 7% faster.'},
    {run_id: '2026-12-27-plan-small', kind: 'fix', measure: 'speed', pull_request: 149, title: 'Postgres keeps the plan of a query',
     story: 'Postgres read each query twice and planned it again for every request. It now does so once per connection, and later requests only send their values.'},
    {run_id: '2026-12-27-first', kind: 'total', measure: 'speed', pull_request: NULL, title: 'All of it together',
     story: 'The version from before this work beside today’s, on DuckDB data. This is more than the fixes above add up to, because the first round of speed work came before the benchmark could measure single fixes. On DuckDB data the older build ran with 32 workers and the newer one with 8, which alone makes the newer one about 7% faster.'}
], recursive := true));

-- What each part of a quackapi request looks like in a stack. Where two rules match one function, the later rule wins.
CREATE OR REPLACE VIEW project_layers AS
SELECT UNNEST([
    {layer: 'http', frame: '(Httplib|httplib)'},
    {layer: 'quackapi', frame: '(QuackapiHttpServer::|duckdb::Quackapi)'},
    {layer: 'json', frame: '(RowWriter|yyjson|JsonWrit)'},
    {layer: 'start and end query', frame: 'duckdb::(ClientContext::|TransactionContext::|QueryResult::|PreparedStatement::)'},
    {layer: 'open and close connection', frame: 'duckdb::(Connection::~?Connection|ClientContext::~?ClientContext|ClientContext::Destroy|ClientData::)'},
    {layer: 'parse', frame: 'duckdb::(Parser::|ParseIterator::|StatementIterator::|ClientContext::ParseStatements)'},
    {layer: 'bind', frame: 'duckdb::(Binder::|Planner::)'},
    {layer: 'optimize', frame: 'duckdb::(Optimizer::|Planner::Optimize)'},
    {layer: 'physical plan', frame: 'duckdb::PhysicalPlanGenerator::'},
    {layer: 'execute', frame: 'duckdb::(Executor::|ExecutorTask::|PipelineTask::|PipelineExecutor::)'},
    {layer: 'postgres client', frame: '(^PQ|^pq|duckdb::(anon::)?Postgres|QuackapiPostgres)'}
], recursive := true);

-- The layers in groups, for people.
CREATE OR REPLACE VIEW project_layer_groups AS
SELECT UNNEST([
    {place: 1, title: 'Plan the query', css: 'plan', layers: ['parse', 'bind', 'optimize', 'physical plan']},
    {place: 2, title: 'Run the query', css: 'run', layers: ['execute']},
    {place: 3, title: 'Talk to Postgres', css: 'database', layers: ['postgres client']},
    {place: 4, title: 'Open connection, start and end query', css: 'session', layers: ['start and end query', 'open and close connection']},
    {place: 5, title: 'HTTP and JSON', css: 'web', layers: ['http', 'quackapi', 'json']},
    {place: 6, title: 'Other', css: 'rest', layers: ['other']}
], recursive := true);
