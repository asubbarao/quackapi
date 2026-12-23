# Testing rig: quackapi against FastAPI

One quackapi is the runner. It self-dispatches the same calls to every server being tested, a quackapi and a
FastAPI app with the same routes, and saves every call as Parquet. `rig.sql` is the whole run in one query.

```bash
set -a; . ./env; set +a
taskset -c "$RUNNER_CPUS" "$RUNNER_BIN" -unsigned "$RIG_DIR/rig.duckdb" \
  -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_SHELLFS" -f runner.sql -f setup.sql -f rig.sql
```

## Pick what runs

Tests and servers are rows (`FROM tests; FROM servers;`). The first two CTEs of `rig.sql` choose them:

```sql
WITH picked_tests AS (
    SELECT * FROM tests
    WHERE test = 'json' AND connections = 32
), picked_servers AS (
    SELECT * FROM servers
    WHERE backend = 'duckdb' AND server IN ('quackapi', 'fastapi')
)
```

- `kind = 'speed'` tests run under load. `kind = 'answer'` tests only compare one answer, such as a rejected body.
- To measure a change to quackapi, build it, set `CANDIDATE_BIN`, and add `'quackapi candidate'` to the servers.
- `REPEATS` (default 3), `SECONDS` per measurement (default 5) and `RUN_ID` come from the environment.

## How it works

1. `started` starts each picked server from scratch on the same cores.
2. `calls` joins tests to servers. `templates/call.tera` turns each row into one statement, the same text for every
   port, and `quackapi_selfdispatch` runs them one at a time. The order of servers changes on every repeat.
3. `read_back` reads the saved rows, and the last SELECT puts each server beside FastAPI.

It is safe to run again. Servers restart, and a call with the same `RUN_ID`, test, connections, server and repeat
replaces its own row. Without a `RUN_ID`, each run gets its own. The servers stay up afterwards so you can try them.

A result counts only if `all_correct` (every request got the expected status and none failed), `same_answer` (the
server's sample answer equals FastAPI's) and `ran_alone` (no two calls overlapped) are true.

## Results as data

```sql
SELECT run_id, version, test, connections, median(rps) AS rps, median(p99_ms) AS p99_ms
FROM read_parquet('/tmp/quackapi-rig/calls/**/*.parquet', hive_partitioning := true)
GROUP BY ALL ORDER BY test, connections, run_id;
```

## See where the time goes

`profile.sql` runs the same tests on the same servers with a profiler attached. Profiling slows a server down, so its
results go to `profiles/`, never to `calls/`, and are not compared with FastAPI.

```bash
taskset -c "$RUNNER_CPUS" "$RUNNER_BIN" -unsigned "$RIG_DIR/rig.duckdb" -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_SHELLFS" \
  -cmd "LOAD $LOAD_FLAMEGRAPH" -f runner.sql -f setup.sql -f profile.sql -f profile_views.sql
```

It picks tests and servers in its first two CTEs, like `rig.sql`. `perf` counts CPU time, context switches and system calls
over the whole load and samples the server's stacks in the middle of it. The community extension
[`quack_flamegraph`](https://github.com/kevintruong/quack-flamegraph) reads the stacks. `profile_views.sql` reads the
saved Parquet:

| View | What it shows |
|---|---|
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
RUN_ID=... BACKEND=duckdb TEST='point lookup' "$RUNNER_BIN" -unsigned -cmd "LOAD $LOAD_TERA" -f profile_views.sql -f flame.sql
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
  JSON, quackapi reports `["body"]` and FastAPI `["body", 1]`, so `same_answer` is false for that one test.
- **Postgres client.** quackapi goes through DuckDB's `postgres` extension; FastAPI uses psycopg or asyncpg.
- **Inserts** run on Postgres only: several FastAPI processes cannot write one DuckDB file.

Everything runs on one machine over loopback. Treat results from a four-core machine as preliminary.

## Set up

Linux, DuckDB 2.0 with quackapi, tera, shellfs and postgres, [`oha`](https://github.com/hatoo/oha), `curl`, `jq`,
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
