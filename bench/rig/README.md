# Testing rig: quackapi against FastAPI

One quackapi is the runner. It self-dispatches the same calls to every server being tested, a quackapi and a
FastAPI app with the same routes, and logs every call in DuckDB tables. `rig.sql` does the whole run in one query.

```bash
set -a; . ./env; set +a
taskset -c "$RUNNER_CPUS" "$RUNNER_BIN" -unsigned "$RIG_DIR/rig.duckdb" \
  -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_SHELLFS" -f runner.sql -f setup.sql -f log.sql -f rig.sql
```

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

- Tests of kind `speed` run under load. Tests of kind `answer` only compare one answer, such as a rejected body.
- Servers of kind `tune` are the same servers with 2 to 32 request handlers. Use them to pick the best setting for
  each side, then put it in `setup.sql`.
- To measure a change to quackapi, build it, set `CANDIDATE_BIN`, and add `'quackapi candidate'` to the servers.
- `REPEATS` (default 5), `SECONDS` per measurement (default 5) and `RUN_ID` come from the environment.

## Read the answer

`comparison` puts each server beside FastAPI. Its `verdict` is:

| Verdict | Meaning |
|---|---|
| `faster`, `slower` | Even the closest repeats of the two servers do not overlap |
| `too close to call` | They overlap |
| `too few repeats` | Fewer than 3 repeats |
| `not valid` | A request got the wrong status or failed, the sample answer differs from FastAPI's, or two calls overlapped |
| `same answer` | An `answer` test that matches |

Two columns say how far to trust a number. `load_generator_busy` near 1 means the load generator was the limit, not
the server. `stolen_cpu_s` is CPU time the host took away during the measurement.

## The log

Everything is a table or view in `$RIG_DIR/rig.duckdb`. There is no other log to keep in step with it.

| | One row per |
|---|---|
| `runs` | Run: settings, machine, rig commit, versions of every tool |
| `server_log` | Server and run: exact start command, build, checksum of the binary, start-up time, first output |
| `calls` | Call: exact command, everything `oha` reported, CPU counters before and after, the sample answer, the server's last output |
| `dispatches` | Statement the runner sent: its text, status and error |
| `measurements` (view) | Call, as numbers: rate, latency percentiles, CPU per request, memory, statuses, errors |
| `comparison` (view) | Test, connections and server: medians, spread and verdict |
| `problems` (view) | Anything that went wrong |

`runs`, `server_log`, `calls` and `measurements` are also saved as Parquet in `$RIG_DIR/<table>/run_id=<RUN_ID>/`.

It is safe to run again. Servers restart, and a call with the same `RUN_ID`, test, connections, server and repeat
replaces its own row. Without a `RUN_ID`, each run gets its own. The servers stay up afterwards so you can try them.
Each run empties the Postgres table `writes`, which only the insert test uses.

## What is the same on both sides

| | Every server |
|---|---|
| Load | The same `oha` command: same URLs, bodies, connections, duration and warmup |
| CPU | Pinned to the same two cores. The load generator and the runner have a core each; Postgres shares the runner's, which only waits during a measurement |
| Data | `duckdb`: the same DuckDB file, read by DuckDB 2.0.0. `postgres`: the same SQL text to the same Postgres |
| Concurrency | 32 request handlers, and up to 32 Postgres connections, in total |
| DuckDB engine threads | 1 per process |
| Extras | No access log, no compression, no TLS, HTTP/1.1 keep-alive |

## What cannot be the same

- **Processes.** FastAPI runs two worker processes, one per core, because one Python process cannot use two cores.
  quackapi runs one process with threads.
- **Connections.** quackapi closes a connection after 128 requests by default; uvicorn does not.
- **Error bodies.** A rejected request lists the same fields on both sides, but the wording differs. For malformed
  JSON, quackapi reports `["body"]` and FastAPI `["body", 1]`, so that one test is always `not valid`.
- **Postgres client.** quackapi goes through DuckDB's `postgres` extension; FastAPI uses psycopg or asyncpg.
- **Inserts** run on Postgres only: several FastAPI processes cannot write one DuckDB file.

Everything runs on one machine over loopback. Treat results from a four-core machine as preliminary.

## Set up

Linux, DuckDB 2.0 with quackapi, tera, shellfs and postgres, [`oha`](https://github.com/hatoo/oha), `curl`, `jq`,
`psql`,
`taskset`, `setsid`, `pgrep`, a Postgres you can write to, and a Python environment. Copy `env.example` to `env` and edit it.

```bash
uv venv venv
uv pip install --python venv/bin/python fastapi==0.168.4 'uvicorn[standard]==0.58.0' pydantic==2.14.4 \
  asyncpg==0.32.0 'psycopg[binary]==3.3.10' psycopg_pool duckdb==2.0.0
"$RUNNER_BIN" "$BENCH_DB" -f seed.sql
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
