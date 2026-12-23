# quackapi and FastAPI, same routes, same data

A repeatable speed comparison for Linux. It is written the way duckstack asks for: the test matrix is
rows, Tera fills one shell pipeline per row, `quackapi_selfdispatch` runs it, and the receipts come
back as rows beside the command that produced them. One quackapi process is the runner. It drives the
quackapi under test and FastAPI, which are separate processes, one at a time.

| File | What it holds |
|---|---|
| `seed.sql` | The data: `world` (10,000 rows, as in TechEmpower), `orders` (100,000 rows), `writes` |
| `quackapi_routes.sql`, `quackapi_tables.sql`, `quackapi_pushdown.sql`, `quackapi_writes.sql` | The quackapi side |
| `fastapi_app.py` | The FastAPI side: typed Pydantic models, with DuckDB, psycopg and asyncpg data paths |
| `matrix.sql` | What runs: server setups, requests, connection counts, and the requests used to check answers |
| `run.sql` | Runs the matrix and saves every step in the `steps` table |
| `report.sql` | `contract` (do the answers match?), `cells` (every measurement), `summary` (medians) |
| `metrics.sql` | Saves the run as Parquet, partitioned by `run_id`, for a page or later queries |
| `templates/step.tera` | The one template: a shell pipeline read as a table |

## What is the same on both sides

| | Both servers |
|---|---|
| Load | The same `oha` command: same URLs, bodies, connection count, duration and warmup |
| CPU | Pinned to the same two cores. The load generator has its own core. The runner has its own core too, which Postgres shares; the runner only waits while a measurement runs |
| Answers | 21 requests, good and bad, are compared before any load. Successful bodies match byte for byte |
| Data | `duckdb` track: the same DuckDB file, read by DuckDB 2.0.0. `postgres` track: the same SQL text to the same Postgres |
| Concurrency | 32 handler threads and up to 32 Postgres connections in total |
| DuckDB engine threads | 1 per process |
| Extras | No access log, no compression, no TLS, HTTP/1.1 keep-alive |

One server runs at a time, and the order of servers and requests changes on every repeat. A cell counts only if
every request got the expected status and none failed. The rate counts correct answers only.
(`oha`'s own `requestsPerSec` also counts failed connections.)

## What cannot be the same

- **Processes.** FastAPI runs two worker processes, one per core, because one Python process cannot use two cores.
  quackapi runs one process with threads.
- **Connections.** quackapi closes a connection after 128 requests by default; uvicorn does not.
- **Error bodies.** A rejected request lists the same fields on both sides, but the wording differs, so those
  bodies are 215 and 276 bytes. For malformed JSON, quackapi reports `["body"]` and FastAPI `["body", 1]`.
- **Postgres client.** quackapi goes through DuckDB's `postgres` extension; FastAPI uses psycopg or asyncpg.
  quackapi's pool health check is switched off, because the Python pools do not run one either.
- **Writes to a DuckDB file.** Several FastAPI processes cannot write one file, so inserts are tested on Postgres only.

## Run it

Needs: DuckDB 2.0 with quackapi, tera, shellfs and postgres; [`oha`](https://github.com/hatoo/oha); `curl`,
`taskset`, `setsid`, `pgrep`; a Postgres you can write to; and a Python environment:

```bash
uv venv venv
uv pip install --python venv/bin/python fastapi==0.168.4 'uvicorn[standard]==0.58.0' pydantic==2.14.4 \
  asyncpg==0.32.0 'psycopg[binary]==3.3.10' psycopg_pool duckdb==2.0.0
```

Copy `env.example` to `env`, edit the paths, then from this folder:

```bash
set -a; . ./env; set +a; mkdir -p "$RUN_DIR/raw" "$METRICS_DIR"
duckdb "$BENCH_DB" -f seed.sql      # then copy world, orders and writes to Postgres, see below
taskset -c "$RUNNER_CPUS" duckdb -unsigned "$RUN_DIR/steps.duckdb" -cmd "LOAD quackapi" -cmd "LOAD $LOAD_TERA" -cmd "LOAD $LOAD_SHELLFS" \
  -f matrix.sql -f run.sql -f report.sql -f metrics.sql -c "FROM summary"
```

Copying the data to Postgres:

```sql
ATTACH 'postgresql://bench@127.0.0.1:5433/bench' AS pg (TYPE postgres);
CREATE OR REPLACE TABLE pg.world AS FROM world;
CREATE OR REPLACE TABLE pg.orders AS FROM orders;
CREATE OR REPLACE TABLE pg.writes AS FROM writes;
CALL postgres_execute('pg', 'ALTER TABLE world ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ALTER TABLE orders ADD PRIMARY KEY (id)');
CALL postgres_execute('pg', 'ANALYZE');
```

`MATRIX=tune` runs a short sweep of server settings with 32 connections, to pick each side's best setup.
`MATRIX=main` compares the best setups.
`MATRIX=defaults`, with `SERVER_CPUS` and `LOAD_CPUS` set to every core, leaves both sides at their own defaults.

Give each run its own `RUN_ID`. Every table then holds all runs:

```sql
SELECT run_id, stack, workload, connections, rps, p99_ms
FROM read_parquet('/tmp/qbench/metrics/summary/*/*.parquet')
WHERE track = 'duckdb' ORDER BY workload, connections, run_id, stack;
```

## Known limits

Everything runs on one machine over loopback, so there is no network latency. A four-core machine is tight for a
server, a load generator and Postgres together; treat results from one that size as preliminary.
