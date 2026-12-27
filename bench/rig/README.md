# Testing rig: quackapi against FastAPI

One quackapi is the runner. It self-dispatches the same calls to every server being tested, a quackapi and a
FastAPI app with the same routes, and logs every call in DuckDB tables. `rig.sql` does the whole run in one query.

```bash
set -a; . ./env; set +a
taskset -c "$RUNNER_CPUS" "$RUNNER_BIN" -unsigned "$RIG_DIR/rig.duckdb" \
  -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_SHELLFS" -cmd "LOAD $LOAD_KUVA" -cmd "LOAD $LOAD_QUICKJS" \
  -f runner.sql -f setup_data.sql -f setup.sql -f log.sql -f profile_log.sql -f live_log.sql -f dashboard.sql -f live.sql -f serve.sql -f rig.sql
```

While it runs, http://127.0.0.1:8200/live shows what every server is doing, and http://127.0.0.1:8200/ the results so far.
When it ends, the last step of the query has already saved the results as a web page, `$RIG_DIR/dashboard.html`: one file that opens anywhere.

The latest full comparison is in [RESULTS.md](RESULTS.md).

## Pick what runs

Tests and servers are rows (`FROM tests; FROM servers;`). The first two CTEs of `rig.sql` choose them:

```sql
WITH picked_tests AS (
    SELECT * FROM tests
    WHERE test = 'json' AND connections = 32
), picked_servers AS (
    SELECT * FROM servers
    WHERE kind = 'compare' AND backend = 'duckdb' AND server IN ('quackapi', 'fastapi')
)
```

| Kind of test | What it is |
|---|---|
| `speed` | A load test. `area` says what it covers: small answers, data, request bodies and uploads, large answers (compressed lists, a static file, an event stream), errors, and awkward clients |
| `stress` | A load test that can leave a server stuck for a while. Run it apart from the others; it repeats at most 10 times |
| `long` | One load of two minutes that watches memory (`memory_growth_mb` in `measurements`) |
| `answer` | No load. It only compares one answer, such as a rejected body |

- Servers of kind `tune` are the same servers with 2 to 32 request handlers. Use them to pick the best setting for
  each side, then put it in `setup.sql`. Servers of kind `allocator` use another memory allocator.
- To measure a change to quackapi, build the extension, set `LOAD_CANDIDATE` and `CANDIDATE_LABEL`, and add `'quackapi candidate'`
  to the servers.
- `REPEATS`, `SECONDS` per measurement, `WARMUP` and `RUN_ID` come from the environment.

Every call is saved as it finishes. Start again with the same `RUN_ID` and the run makes only the calls that are
missing. `BATCH=5` stops after the next 5 repeats, so a long run can be done in parts, each with freshly started servers.

## Read the answer

Every repeat measures the servers one right after the other, in a shuffled order, so noise on the machine hits both. That
gives one ratio per repeat (`pairs`), above 1 when quackapi did better. `comparison` reports the median ratio
(`times_fastapi`) and its 95% range (`ratio_low` to `ratio_high`). The range comes from a sign test on the sorted ratios,
so it does not assume a bell curve. Tests with a fixed request rate are judged on 99th percentile latency, the rest on
requests per second (`judged_on`).

| Verdict | Meaning |
|---|---|
| `faster`, `slower` | The whole 95% range is above 1, or below 1 |
| `too close to call` | The range includes 1 |
| `too few repeats` | Fewer than 6 pairs |
| `not valid` | More than 1 in 20 repeats had a wrong status or a failed request, or the sample answer differs from FastAPI's |
| `same answer` | An `answer` test that matches |

The range covers noise on this machine during this run. It says nothing about other hardware.

Two columns say how far to trust a number. `load_generator_busy` near 1 means the load generator was the limit, not
the server. `stolen_cpu_s` is CPU time the host took away during the measurement.

## The log

Everything is a table or view in `$RIG_DIR/rig.duckdb`. There is no other log to keep in step with it.

| | One row per |
|---|---|
| `runs` | Run: settings, machine, rig commit, versions of every tool |
| `server_log` | Server and run: exact start command, build, checksum of the binary, start-up time, first output |
| `call_starts` | Call, written before it starts: a row with no match in `calls` is running or was cut off |
| `calls` | Call: exact command, everything `oha` reported, CPU counters before and after, the sample answer, the server's last output |
| `dispatches` | Statement the runner sent: its text, status and error |
| `measurements` (view) | Call, as numbers: rate, latency percentiles, CPU per request, memory, statuses, errors |
| `pairs` (view) | Repeat: a server, the one beside it, and their ratio |
| `comparison` (view) | Test, connections and server: median ratio, 95% range, spread and verdict |
| `problems` (view) | Anything that went wrong |

`runs`, `server_log`, `calls`, `measurements` and `comparison` are also saved as Parquet in `$RIG_DIR/<table>/run_id=<RUN_ID>/`.

Without a `RUN_ID`, each run gets its own. The servers stay up afterwards so you can try them.
Each run empties the Postgres table `writes`, which only the insert test uses.

## See where the time goes

`profile.sql` runs the same tests on the same servers with a profiler attached. Profiling slows a server down, so its
results go to the table `profiles`, never to `calls`, and are not compared with FastAPI.

```bash
taskset -c "$RUNNER_CPUS" "$RUNNER_BIN" -unsigned "$RIG_DIR/rig.duckdb" -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_SHELLFS" \
  -cmd "LOAD $LOAD_FLAMEGRAPH" -f runner.sql -f setup_data.sql -f setup.sql -f log.sql -f profile_log.sql -f profile.sql
```

It picks tests and servers in its first two CTEs and logs its run, servers and statements like `rig.sql`. `perf` counts CPU time, context switches and system calls
over the whole load and samples the server's stacks in the middle of it. The community extension
[`quack_flamegraph`](https://github.com/kevintruong/quack-flamegraph) reads the stacks. `profiles`
has the same key columns as `calls`, and these views read it. To see what a change took away, pick both builds in `picked_servers`: the page
then puts their CPU time side by side.

| View | What it shows |
|---|---|
| `profiled_loads` | Each profiled load: samples, sampling rate, rate reached, and `times_unprofiled`, the part of its normal speed it kept |
| `layer_time` | CPU per request in HTTP, parsing, binding, optimizing, executing, the Postgres client and so on, and how much of it is memory allocation |
| `function_time` | CPU per request in each function: itself, and with everything it calls |
| `request_counts` | System calls, context switches and CPU milliseconds per request, counted rather than sampled |
| `profiled_stacks` | Every different stack, for your own questions |

```sql
PIVOT (SELECT backend, test, layer, us_per_request FROM layer_time WHERE run_id = '...') ON layer USING round(sum(us_per_request), 1);
```

`layers` holds the rules that put a function in a layer, as rows. They are applied when you read, so a changed rule also
changes old runs. `flame.sql` draws one profile as a flame graph page:

```bash
RUN_ID=... BACKEND=duckdb TEST='point lookup' "$RUNNER_BIN" -unsigned "$RIG_DIR/rig.duckdb" -cmd "LOAD $LOAD_TERA" -f flame.sql
```

CPU time is not the whole wait: time spent waiting for Postgres shows up as context switches and `recvfrom` calls, not as
CPU. Python's own functions have no names in these stacks, so profile quackapi servers only.

It needs Linux `perf` (`linux-tools-generic`) and permission to use it (root, or `kernel.perf_event_paranoid` at 1 or
lower plus readable tracepoints). Servers must not be stripped of symbols; quackapi's release build is not.
`INSTALL quack_flamegraph FROM community` works where the extension is published for your DuckDB. To build it for DuckDB 2.0:

```bash
git clone https://github.com/kevintruong/quack-flamegraph && cd quack-flamegraph && git checkout 253fab90
sed -i 's/version = "~1.10505.0"/version = "=1.20000.2"/' Cargo.toml && cargo build --release
python3 "$HOME/quackapi/extension-ci-tools/scripts/append_extension_metadata.py" -l target/release/libquack_flamegraph.so \
  -n quack_flamegraph -p linux_amd64 -dv v1.2.0 -ev 0.1.0 --abi-type C_STRUCT -o quack_flamegraph.duckdb_extension
```

## Watch a run live

It is on by default: open http://127.0.0.1:8200/live during a run. `LIVE` in `env` is the only setting:

| `LIVE` | What it does |
|---|---|
| empty | Samples every server from outside |
| `inside` | Also asks each quackapi about its running requests. For finding causes, not for numbers you publish |
| `flame` | Also samples the stacks of the quackapi under load for a second at a time, and draws them as a flame graph. It needs `perf` (`PERF_BIN`) and `-cmd "LOAD $LOAD_FLAMEGRAPH"`, and it slows the server while it samples |
| `off` | No samples |

To open both pages after a run has ended, use the usual command without `-f serve.sql -f rig.sql`, and end it with
`-c "FROM quackapi_serve(8200, block := true)"`. `/live` then lists the last run's finished calls, and its charts are empty.

Once a second the runner stores what the kernel says, as text, in `live_raw`. Every 30 seconds, or every 2 while somebody has the
page open, that becomes a row per server in `live_samples`. Rows stay with the run, so any load can be looked at again later;
the last 30 seconds of a run are added when `/live` is next opened.
`live_rates` turns the counters into rates.

| On the page | Where it comes from |
|---|---|
| Requests per second | TCP segments received, counted by the kernel for each open connection. A request of these tests is one segment. Checked against `oha`: 38,666 and 37,789 per second |
| Mean latency | Connections divided by requests per second, because every connection always has one request open. Wrong for the tests with a fixed rate |
| Waiting | Connections with a request the server has not read yet |
| CPU, memory, threads | `/proc`, for the server and all its processes |

All of it is read from outside, the same way for FastAPI and quackapi. The rate is too low for tests that reconnect for every
request, because closed connections take their counters with them. It needs `ss` (package `iproute2`).

`LIVE=inside` also asks each quackapi under load about itself, into `live_inside`: requests in progress with their SQL and
stage, busy workers, latency per route, and DuckDB's memory. It needs a quackapi with `quackapi_active_requests()`.
FastAPI has no counterpart.

What watching costs, as requests per second watched / not watched, in pairs of 2-second loads with 32 connections on 4 cores:

| | quackapi | FastAPI |
|---|---|---|
| `json` on DuckDB, page open, 8 pairs (mean) | 1.04 ± 0.03 | 1.02 ± 0.03 |
| `point lookup` on Postgres, page closed, 28 pairs (median) | 0.98 | 0.98 |
| `json` on DuckDB, `LIVE=inside`, page open, 8 pairs (mean) | 0.96 ± 0.02 | not asked |

Both `json` rows were measured before sampling became about three times cheaper. The Postgres row is within the noise of a busy
machine (one mean was 1.11 ± 0.10, the other 0.97 ± 0.03). Postgres shares the runner's core, and an open page costs that core
about 5% of its time, so close the page during Postgres runs that you publish.

The runner needs a core of its own (`RUNNER_CPUS`), or watching takes time from the servers or the load generator.

The charts come from the community extension [`duckfn_kuva`](https://github.com/shijianjs/duckfn-kuva), one SQL function that
turns a JSON description into an SVG. `INSTALL duckfn_kuva FROM community` works where it is published for your DuckDB;
otherwise build it like `quack_flamegraph` above, with nothing to change in `Cargo.toml`.

[EXTENSIONS.md](EXTENSIONS.md) lists the community extensions that were considered for the rig, and why each is in or out.

## The dashboard

`dashboard.sql` adds a page that answers, for each run: is quackapi faster, on which tests, by how much, how sure is that, and
what each fix changed. It needs [`quickjs`](https://github.com/Query-farm/quickjs), which draws the charts, beside tera.

| Section | What it shows | Where its numbers come from |
|---|---|---|
| Overview | The same test on every kind of data, as a grid of ratios | `speeds_against_fastapi` |
| History | Every full run (50 repeats or more), as bars, lines and in 3D | `milestones` |
| Fixes | What each change did to every test it ran on, before and after | `fixes`, `fix_effects` |
| Every test | Ratio and range, with a filter. A test opens to latency, errors and the ratio of every repeat | `dashboard_data` |
| More clients, Cost | Both servers by number of connections, and speed beside memory, latency and CPU | `server_speeds` |
| Flame graph | Where one request's CPU time goes, for the newest profiled run of each kind of data | `flame_boxes`, `layer_time` |

A fix is one row in `fixes.sql` and one run that had both builds in it, `quackapi` without the change and `quackapi candidate` with it.
Both ran in turns on one machine, so `fix_effects` compares them repeat by repeat, with the same 95% range as `comparison`. Runs from
different days are only compared through their ratio to FastAPI, because the machines differ.

The usual command serves it at `/`, and `/?run=<RUN_ID>` shows an older run. Every request reads the tables again, so a new run
needs nothing more.

Only one process can open `rig.duckdb`. To serve the page without the runner, read the Parquet copies:

```bash
"$RUNNER_BIN" -unsigned -no-agent -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_QUICKJS" -cmd "LOAD quackapi" \
  -f log.sql -f profile_log.sql -f dashboard_files.sql -f dashboard.sql -c "FROM quackapi_serve(8200, block := true)"
```

`rig.sql` saves the same page as `$RIG_DIR/dashboard.html` at the end of every run and every `BATCH`: its last two CTEs render
`templates/save_page.tera` and self-dispatch it, once the measurements are in. It needs `dashboard.sql` and quickjs loaded, as in the usual command.
Without them the run still finishes, and the missing page is a row in `problems`. After a tuning run the page shows the newest run that compares with FastAPI.
To save an older run's page, set `RUN_ID` and use `-f dashboard_page.sql` in place of the last part of the command above.

The ratio, its 95% range and the verdict are those of `comparison`. A run that is still going is marked partial. A run is marked
preliminary, with the reasons, if it has fewer than 6 repeats, ran on 4 cores or fewer, or if in more than 5% of its measurements
the host took CPU time away or the load generator was the limit. Tests with a fixed request rate compare 99th percentile latency.
The newest tuning run shows on every page, as speed and latency by number of request handlers.

## Where quackapi's routes come from

`generate.sql` writes them from the FastAPI app, into `generated_duckdb.sql` and its neighbours for Postgres, SQLite and MySQL. quackapi's
`quack_from_routes` and `quack_from_models` read the routes and Pydantic models, and the community extension
`sitting_duck` reads the function signatures. Methods, paths, parameters, limits, defaults, status codes and the 404 answer
all come from the Python file. A function body cannot be turned into SQL, so the SQL of each route is a row in
`quackapi_handlers.sql`. After changing either file, run:

```bash
"$RUNNER_BIN" -unsigned -cmd "LOAD sitting_duck" -cmd "LOAD $LOAD_TERA" -cmd "LOAD quackapi" -f quackapi_handlers.sql -f generate.sql
```

It also lists any FastAPI route that has no SQL yet.

## What is the same on both sides

| | Every server |
|---|---|
| Load | The same `oha` command: same URLs, bodies, connections, duration and warmup |
| CPU | Pinned to the same two cores. The load generator and the runner have a core each; Postgres and MySQL share the runner's, which only waits during a measurement |
| Data | `duckdb`: the same DuckDB file, read by DuckDB 2.0.0. `postgres`, `mysql`: the same SQL text to the same database. `sqlite`: the same SQL text on the same file. `parquet`: the same DuckDB views of the same files |
| Concurrency | The best total for each side in a tuning run from 2 to 32 handlers: 8 for quackapi and 16 for FastAPI on DuckDB, 32 for both on Postgres |
| DuckDB engine | The official build of DuckDB 2.0.0: quackapi's extension in the command line program, FastAPI's Python package. A DuckDB that you compile yourself can be slower |
| DuckDB engine threads | 1 per process |
| Extras | No access log, no compression except in the gzip test, no TLS, HTTP/1.1 keep-alive |

## What cannot be the same

- **Processes.** FastAPI runs two worker processes, one per core, because one Python process cannot use two cores.
  quackapi runs one process with threads.
- **Connections.** quackapi closes a connection after 10,000 requests by default; uvicorn does not.
- **Compression.** Both use gzip on the same list. FastAPI's level is set to 6; quackapi's cannot be chosen. The answers
  are the same size to within 1%.
- **Streams.** quackapi gives at most half of its handlers to event streams, so that test uses 2 connections.
- **Error bodies.** A rejected request lists the same fields on both sides, but the wording differs. For malformed
  JSON, quackapi reports `["body"]` and FastAPI `["body", 1]`, so that one test is always `not valid`.
- **Postgres client.** quackapi goes through DuckDB's `postgres` extension; FastAPI uses psycopg or asyncpg.
- **SQLite client.** FastAPI uses Python's own `sqlite3`, with a connection per thread that stays open. quackapi goes through DuckDB's `sqlite`
  extension, and keeps the file open between requests of a `sqlite_query` route.
- **MySQL client.** FastAPI uses asyncmy, which sends one message for a query. quackapi goes through DuckDB's `mysql` extension, which
  sends several, a transaction among them. Neither compresses the connection: the rig attaches with `compress=false`.
- **Pool size.** quackapi may open two Postgres or MySQL connections for each handler, 64 here, and FastAPI opens 32. To run two quackapi
  servers beside FastAPI, raise Postgres's `max_connections` above its default of 100.
- **Writes** to a DuckDB file: FastAPI has one process there, not two, because several cannot write one file.

Everything runs on one machine over loopback. Treat results from a four-core machine as preliminary.

## The data

`seed.sql` holds the two plain tables. The rest exists to find what plain data hides. Every value comes from `hash()` of the
row number, so everyone who builds it with the same DuckDB version gets the same rows.

| Table | Rows | What it tests |
|---|---|---|
| `accounts` | 10,000 | A column of every type. Rows 1 to 5 hold extreme values: the largest and smallest dates, 2^53 + 1, NaN. From row 5,001 a third of every column but the id is NULL |
| `customers` | 5,000 | Structs, lists, maps and JSON in one row, an ENUM, and the other side of the join with `orders` |
| `wide` | 10,000 | 50 columns, so cost per column shows |
| `texts` | 1,000 | Quotes, control characters, emoji, right-to-left and combining text, from 36 bytes to 17 KB |
| `vectors` | 1,000 | Lists of 384 numbers with every digit |
| `orders` through `/export` | 1 to 100,000 | One route that answers with 120 bytes to 12 MB |
| `events` | 10,000,000 | 800 MB on disk for a server with 512 MB of memory, asked for evenly and by Zipf's law |
| `stock`, `stock_moves` | 2,000,000 | Insert, update and delete, alone, on the same few rows, and while others read |

The tests that insert or delete put their table back before every repeat (`before_load` in `setup_data.sql`), through two routes that are not
measured. Otherwise the faster server would have fewer rows left to delete in each later repeat.

`setup_data.sql` declares the tests and the two server setups this needs, `duckdb writable` and `duckdb big`. In both, FastAPI and
quackapi get the same CPU, memory and file. FastAPI writes from one process, because processes cannot share a DuckDB file
they write, so there it can use only one of the two cores for Python. Every server has 32 handlers in both setups; the tuning run has
not covered them yet.

### SQLite, MySQL and Parquet

| Store | How quackapi reads it | What is left out |
|---|---|---|
| `sqlite` | `sqlite_query`, with a cast for each number because it answers in text | `accounts`, `customers` with its nested columns, `vectors`: SQLite has no date, decimal, UUID or list type |
| `sqlite writable` | The same, on a file with write-ahead logging. Both FastAPI processes write it, which SQLite allows | |
| `mysql` | `mysql_query` | The same tables as for `sqlite`, and writes |
| `parquet` | The DuckDB routes unchanged, over views of Parquet files. FastAPI reads the same views | Writes |

Three things about `sqlite_query` are easy to get wrong, and each gives a wrong answer without an error:

- Write parameters as `?1`, `?2`. SQLite takes `$2` for a name and numbers it by where it first stands, so
  `SET quantity = $2 WHERE id = $1` swaps the two.
- Give an `INSERT`, `UPDATE` or `DELETE` that has parameters a `RETURNING`. Without it, version e223dc0149 of the extension runs
  the statement with NULL in place of each parameter.
- Reading an attached SQLite table works, but the extension sends no `WHERE`, `ORDER BY` or `LIMIT` to SQLite. Finding one row reads the
  whole table. The `mysql` extension does send them.

This is why `moves are stored` and `deleted row is gone` read back what was written: a status of 201 or 204 does not show that.

The routes over this data are written by hand on both sides (`fastapi_data.py`, `quackapi_data.sql` and its neighbours), unlike the
rest, which `generate.sql` writes from the FastAPI app. The answer checks show that they match.

Two values have no JSON form that everyone agrees on, so the routes settle them: money is sent as text, which is what
Pydantic does with a `Decimal`, and bytes as base64. quackapi repeats a write that loses a conflict for up to five seconds;
the FastAPI app does the same.

The JSON column, map and timestamp answers need a quackapi that writes them as the OpenAPI document promises. An older build shows
`not valid` for `every type` and `nested values`.

## Set up

Linux, DuckDB 2.0 with quackapi, tera, shellfs, postgres, sqlite and mysql, [`oha`](https://github.com/hatoo/oha), `curl`, `jq`,
`psql`,
`taskset`, `setsid`, `pgrep`, a Postgres and a MySQL 8 you can write to, and a Python environment. Copy `env.example` to `env` and edit it.

```bash
uv venv venv
uv pip install --python venv/bin/python fastapi==0.168.4 'uvicorn[standard]==0.58.0' pydantic==2.14.4 python-multipart==0.0.37 \
  asyncpg==0.32.0 'psycopg[binary]==3.3.10' psycopg_pool duckdb==2.0.0 pytz asyncmy==0.3.0
uv venv cli && uv pip install --python cli/bin/python duckdb-cli==2.0.0   # QUACKAPI_BIN is duckdb_cli/duckdb in its site-packages, not cli/bin/duckdb
"$RUNNER_BIN" "$BENCH_DB" -f seed.sql -f seed_rich.sql
"$RUNNER_BIN" "$BIG_DB" -f seed_big.sql   # about 20 seconds and 800 MB
"$RUNNER_BIN" "$BENCH_DB" -cmd "LOAD $LOAD_SQLITE" -cmd "ATTACH '$SQLITE_DB' AS lite (TYPE sqlite, JOURNAL_MODE 'WAL')" -f seed_sqlite.sql
"$RUNNER_BIN" "$BENCH_DB" -cmd "LOAD $LOAD_MYSQL" -cmd "ATTACH '$MYSQL_DSN' AS my (TYPE mysql)" -f seed_mysql.sql
mkdir -p "$PARQUET_DIR"
"$RUNNER_BIN" "$PARQUET_DB" -cmd "LOAD quackapi" -cmd "ATTACH '$BENCH_DB' AS source (READ_ONLY)" -f seed_parquet.sql
```

Then copy the data to Postgres:

```sql
ATTACH 'postgresql://bench@127.0.0.1:5433/bench' AS pg (TYPE postgres);
CREATE OR REPLACE TABLE pg.world AS FROM world;
CREATE OR REPLACE TABLE pg.orders AS FROM orders;
CREATE OR REPLACE TABLE pg.writes AS FROM writes;
CALL postgres_execute('pg', 'ALTER TABLE world ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ALTER TABLE orders ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ANALYZE');
```

`seed_rich_postgres.sql` copies the richer tables the same way. Where DuckDB's own download site is blocked, PyPI carries its signed
extensions as `duckdb-extension-sqlite-scanner` and `duckdb-extension-mysql-scanner`; DuckDB checks the signature when it loads them. The `duckdb big` servers need root, or a memory cgroup you may write
to (`MEMORY_CGROUP`), because the rig limits their memory and empties the page cache before each of their measurements.
