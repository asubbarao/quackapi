# Benchmarks

**There is no published comparison of quackapi with anything else yet.** The one with FastAPI is not finished.

An earlier version of this page had a table from July 2026. It was removed because nobody can check it: the raw
measurements were not kept, and it used a direct Postgres connection that quackapi no longer has.

## What may be published

A number that compares quackapi with another framework goes in this repository only if all of these hold:

- It comes from a saved run, and the text names the run, the machine and the quackapi commit.
- Both servers had the same endpoints, data, processor cores and load, and returned the same answers.
- Requests that failed or returned the wrong answer do not count as fast ones.
- It includes the cases where quackapi was slower.

The results then go in the [Speed section](../README.md#speed) of the main page.

## What is in this folder

| | |
|---|---|
| `run.sh`, `routes.sql`, `fastapi_app.py`, `scenarios/`, `report.sql` | The first comparison harness: four endpoints over one Postgres database, loaded with [k6](https://k6.io) |
| `llm_*`, `fanout_*`, `mock_upstream.py` | Endpoints that call another service, one call or many at once |
| [`large_response.sql`](large_response.sql) | Compares JSON and Arrow output for a large result |
| [`arrow/`](arrow/run.py) | Times JSON and Arrow, answers and inserts, in quackapi and in FastAPI. The command is at the top of `run.py` |
| [LLM_GATEWAY.md](LLM_GATEWAY.md), [PG_ATTACH_CONCURRENCY.md](PG_ATTACH_CONCURRENCY.md) | Investigations of two slowdowns, on the versions they name. Causes and fixes, not a comparison |

## Run the first harness

It needs a Postgres you can write to, k6, [uv](https://docs.astral.sh/uv/) and a
[source build](../docs/guide/install.md#from-source). Create the data once:

```sql
CREATE TABLE bench_rows AS
SELECT i::INTEGER AS id, 'name-' || i AS name, (i * 1.5)::NUMERIC AS value,
       TIMESTAMP '2026-01-01' + i * INTERVAL '1 second' AS ts
FROM generate_series(1, 100000) AS s(i);
ALTER TABLE bench_rows ADD PRIMARY KEY (id);
CREATE TABLE bench_writes (id BIGINT, note TEXT, ts TIMESTAMP DEFAULT current_timestamp);
```

Then, from the top folder of the repository:

```sh
uv venv bench/.venv
uv pip install --python bench/.venv/bin/python fastapi 'uvicorn[standard]' 'psycopg[binary]' psycopg_pool
export DUCKDB_BIN=$PWD/build/release/duckdb
export QUACKAPI_EXT=$PWD/build/release/extension/quackapi/quackapi.duckdb_extension
export K6=$(command -v k6) PSQL=$(command -v psql)
export PG_DSN=postgresql://user:password@127.0.0.1:5432/quackbench
bash bench/run.sh
```

`bash bench/run.sh hello item` runs part of it. Each run gets its own folder in `bench/results/` with the
settings, versions, raw measurements and server logs. A measurement with a failed request, a wrong answer or a
lost write is marked `valid=false` with the reason.
