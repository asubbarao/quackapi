# Benchmark: quackapi against FastAPI

This folder is a setup for [bench-runner](https://github.com/asubbarao/bench-runner), which compares servers under load. It holds a quackapi
server and a FastAPI app with the same routes, the data, and the tests. How a run works, how to read a verdict, the live page and
profiling are in the runner's README.

```bash
git clone https://github.com/asubbarao/bench-runner ../bench-runner
../bench-runner/bench-runner run bench --tests "test = 'json'" --servers "backend = 'duckdb' AND kind = 'compare'"
```

The latest full comparison is in [RESULTS.md](RESULTS.md). The same run as a page with charts: [asubbarao.github.io/quackapi](https://asubbarao.github.io/quackapi/), kept in [site/](site/index.html) and published when a change to it reaches main.

## What may be published

A number that compares quackapi with another framework goes in this repository only if all of these hold:

- It comes from a saved run, and the text names the run, the machine and the quackapi commit.
- Both servers had the same endpoints, data, processor cores and load, and returned the same answers.
- Requests that failed or returned the wrong answer do not count as fast ones.
- It includes the cases where quackapi was slower.

The results then go in the [Speed section](../README.md#speed) of the main page.

## Pick what runs

| Kind of test | What it is |
|---|---|
| `speed` | A load test, and the default. `area` says what it covers: small answers, data, request bodies and uploads, large answers, errors, and awkward clients |
| `stress` | A load test that can leave a server stuck for a while. Run it apart from the others; it repeats at most 10 times |
| `long` | One load of two minutes that watches memory (`memory_growth_mb` in `measurements`) |
| `answer` | No load. It only compares one answer, such as a rejected body |

| Kind of server | What it is |
|---|---|
| `compare` | The default: quackapi and the fastest FastAPI for each kind of data |
| `extra` | `fastapi sync` on Postgres, with plain functions in place of async ones |
| `tune` | The same servers with 2 to 32 request handlers, to pick the best setting for each side |
| `allocator` | The same servers with another memory allocator |

Every run empties the Postgres table `writes`, which only the insert test uses.

## Measure a change to quackapi

Build the extension, and name the file. A second server, `quackapi candidate`, then runs beside quackapi and FastAPI:

```bash
LOAD_CANDIDATE="'/tmp/new/quackapi.duckdb_extension'" CANDIDATE_LABEL='my change' ../bench-runner/bench-runner run bench --run-id my-change
```

To put the change on the results page, add a row to `project_fixes` in `pages.sql` with the name of that run.

## Check that a change costs no speed

`check_speed.sh` runs an old and a new build side by side on seven tests of DuckDB routes, and ends with exit code 3 if one is clearly more than 3% slower.
It takes about ten minutes. CI runs it on every pull request, against the newest build of main. The label `skip speed check` turns it off for a pull request that is meant to cost speed.

```bash
OHA_BIN=oha bench/check_speed.sh DUCKDB OLD_EXTENSION NEW_EXTENSION ../bench-runner/bench-runner
```

Small slowdowns get past it, so a full run still decides what is published.

## Check the answers

`check_answers.sh` builds the data in a temporary folder, asks both sides every request once without load, and fails if an answer differs. CI runs it on
every pull request, for all kinds of data except MySQL and the ten million rows.

```bash
PYTHON_BIN=venv/bin/python PG_DSN=postgresql://bench@127.0.0.1:5433/answers bench/check_answers.sh DUCKDB QUACKAPI_EXTENSION ../bench-runner/bench-runner
```

## What is in this folder

| | |
|---|---|
| `setup.sql`, `setup_data.sql`, `setup_upstream.sql`, `pages.sql` | The servers, the tests, and what the results page calls them |
| `fastapi_app.py`, `fastapi_data.py`, `fastapi_upstream.py` | The FastAPI side |
| `quackapi_*.sql`, `generated_*.sql` | The quackapi side |
| `seed*.sql` | The data |
| [`arrow/`](arrow/run.py) | Apart from the rest: times JSON and Arrow, answers and inserts, on both sides. The command is at the top of `run.py` |

## Where quackapi's routes come from

`generate.sql` writes them from the FastAPI app, into `generated_duckdb.sql` and its neighbours for Postgres, SQLite and MySQL. quackapi's
`quack_from_routes` and `quack_from_models` read the routes and Pydantic models, and the community extension
`sitting_duck` reads the function signatures. Methods, paths, parameters, limits, defaults, status codes and the 404 answer
all come from the Python file. A function body cannot be turned into SQL, so the SQL of each route is a row in
`quackapi_handlers.sql`. After changing either file, run:

```bash
"$RUNNER_BIN" -unsigned -cmd "LOAD sitting_duck" -cmd "LOAD tera" -cmd "LOAD quackapi" -f quackapi_handlers.sql -f generate.sql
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
  JSON, FastAPI adds the position, `["body", 1]`, and quackapi reports `["body"]`; the runner counts these as the same answer.
- **Postgres client.** quackapi goes through DuckDB's `postgres` extension; FastAPI uses psycopg or asyncpg.
- **SQLite client.** FastAPI uses Python's own `sqlite3`, with a connection per thread that stays open. quackapi goes through DuckDB's `sqlite`
  extension, and keeps the file open between requests of a `sqlite_query` route.
- **MySQL client.** FastAPI uses asyncmy, which sends one message for a query. quackapi goes through DuckDB's `mysql` extension, which
  sends several, a transaction among them. Neither compresses the connection: quackapi attaches with `compress=false`.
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

### Routes that call another service

`setup_upstream.sql` tests routes that ask another service, once or many times at once, before they answer: 10 and 50 calls at a time, and
an LLM gateway for embeddings and chat. The other service is `upstream.py`. It runs on the runner's core and answers after 20, 50 or 200 ms.
In the test `upstream logged`, each answer is also written to a DuckDB file, so FastAPI has one process there. quackapi has 256 workers and 256
`async_threads`. FastAPI calls out with aiohttp, because httpx was many times slower. Pick them with `--servers "backend = 'upstream'"`.

## Set up

First [set up the runner](https://github.com/asubbarao/bench-runner#set-up). This comparison also needs the DuckDB extensions `postgres`, `sqlite` and `mysql`,
`psql`, a Postgres and a MySQL 8 you can write to, and a Python environment. Copy `env.example` to `env` and edit it, then run `set -a; . ./env; set +a`.

```bash
uv venv venv
uv pip install --python venv/bin/python -r requirements.txt
uv venv cli && uv pip install --python cli/bin/python duckdb-cli==2.0.0   # QUACKAPI_BIN is duckdb_cli/duckdb in its site-packages, not cli/bin/duckdb
"$RUNNER_BIN" "$BENCH_DB" -f seed.sql -f seed_rich.sql
"$RUNNER_BIN" "$BIG_DB" -f seed_big.sql   # about 20 seconds and 800 MB
"$RUNNER_BIN" "$BENCH_DB" -cmd "LOAD $LOAD_SQLITE" -cmd "ATTACH '$SQLITE_DB' AS lite (TYPE sqlite, JOURNAL_MODE 'WAL')" -f seed_sqlite.sql
"$RUNNER_BIN" "$BENCH_DB" -cmd "LOAD $LOAD_MYSQL" -cmd "ATTACH '$MYSQL_DSN' AS my (TYPE mysql)" -f seed_mysql.sql
"$RUNNER_BIN" "$BENCH_DB" -cmd "LOAD $LOAD_POSTGRES" -cmd "ATTACH '$PG_DSN' AS pg (TYPE postgres)" -f seed_postgres.sql -f seed_rich_postgres.sql
mkdir -p "$PARQUET_DIR"
"$RUNNER_BIN" "$PARQUET_DB" -cmd "LOAD quackapi" -cmd "ATTACH '$BENCH_DB' AS source (READ_ONLY)" -f seed_parquet.sql
```

Where DuckDB's own download site is blocked, PyPI carries its signed
extensions as `duckdb-extension-sqlite-scanner` and `duckdb-extension-mysql-scanner`; DuckDB checks the signature when it loads them. The `duckdb big` servers need root, or a memory cgroup you may write
to (`MEMORY_CGROUP`), because the setup limits their memory and empties the page cache before each of their measurements.
