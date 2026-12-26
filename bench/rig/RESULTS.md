# Results: quackapi against FastAPI, 100 repeats

Run `2026-12-25-full`: 153 comparisons over eight sets of data, 100 repeats each, 30,600 measurements of one second after half
a second of warmup. No request failed, and both sides gave the same answers. quackapi was main at commit `877c9df`. FastAPI was
0.168.4 on uvicorn 0.58.0 with uvloop. Everything ran on one four-core cloud machine (Xeon at 2.1 GHz), so treat the numbers as
preliminary. The [README](README.md) says how the rig works, what is the same on both sides and what cannot be.

| Data | quackapi faster | FastAPI faster | Too close to call |
|---|---|---|---|
| DuckDB | 40 | 3 | 0 |
| DuckDB, 10 million rows | 1 | 0 | 0 |
| DuckDB, writable | 7 | 0 | 0 |
| Parquet | 22 | 2 | 1 |
| Postgres | 18 | 4 | 6 |
| SQLite | 18 | 2 | 1 |
| SQLite, writable | 6 | 1 | 0 |
| MySQL | 7 | 11 | 3 |
| All | 119 | 23 | 11 |

"Faster" and "slower" mean that the 95% range of the 100 paired ratios lies on one side of 1, however small the difference. With 153
comparisons, a few that sit close to 1 can land there by chance.

## Where FastAPI is still faster

In 15 of these 23, quackapi reaches at least 0.90 times FastAPI.

| Data | Test | Connections | Times FastAPI | 95% range | p99 latency ratio |
|---|---|---|---|---|---|
| Postgres | `join 20` | 32 | 0.72 | 0.71 to 0.75 | 1.50 |
| MySQL | `list 20` | 32 | 0.78 | 0.73 to 0.83 | 1.58 |
| MySQL | `response 120 B` | 32 | 0.79 | 0.77 to 0.80 | 0.82 |
| DuckDB | `upload 1 MB` | 32 | 0.80 | 0.78 to 0.82 | 1.11 |
| MySQL | `join 20` | 32 | 0.82 | 0.81 to 0.86 | 1.04 |
| MySQL | `point lookup` | 32 | 0.88 | 0.86 to 0.89 | 0.78 |
| DuckDB | `body 100 KB` | 32 | 0.89 | 0.87 to 0.92 | 0.78 |
| MySQL | `response 1 KB` | 32 | 0.89 | 0.87 to 0.90 | 0.79 |
| Postgres | `every type` | 32 | 0.90 | 0.88 to 0.93 | 1.31 |
| Postgres | `every type with NULLs` | 32 | 0.90 | 0.88 to 0.92 | 1.24 |
| MySQL | `lookup during a report` | 32 | 0.90 | 0.88 to 0.91 | 1.10 |
| Postgres | `lookup during a report` | 32 | 0.92 | 0.91 to 0.95 | 1.46 |
| SQLite, writable | `delete a row` | 32 | 0.92 | 0.88 to 0.94 | 0.88 |
| MySQL | `mixed reads` | 32 | 0.92 | 0.90 to 0.96 | 0.96 |
| Parquet | `filtered search` | 32 | 0.94 | 0.92 to 0.97 | 0.68 |
| MySQL | `hard text` | 32 | 0.94 | 0.92 to 0.96 | 0.94 |
| SQLite | `50 columns` | 32 | 0.95 | 0.94 to 0.97 | 0.84 |
| MySQL | `50 columns` | 32 | 0.95 | 0.92 to 0.98 | 0.99 |
| MySQL | `point lookup 2000/s` | 32 | 0.95 | 0.92 to 0.97 | 1.05 |
| Parquet | `50 columns` | 32 | 0.96 | 0.94 to 0.99 | 0.72 |
| MySQL | `point lookup` | 256 | 0.96 | 0.95 to 0.99 | 0.13 |
| DuckDB | `new connections 1000/s` | 32 | 0.97 | 0.95 to 0.99 | 1.03 |
| SQLite | `join 100k` | 32 | 0.98 | 0.95 to 1.00 | 0.89 |

- **Uploads, large bodies and `every type` on Postgres.** Fixed after this run, see the next section.
- **Small MySQL queries.** DuckDB's `mysql` extension prepares, executes and closes a statement for each request. asyncmy sends one query.
- **`lookup during a report` on Postgres.** The test counts only the lookups. Through quackapi, Postgres plans the report with its parameter's value and gives it a
  parallel worker, so reports finish sooner and leave less of its core for the lookups.
- **`join 20` on Postgres.** Postgres plans the join again for every request (`pgbench` takes 0.22 ms this way and 0.11 ms with a prepared statement).
  DuckDB's `postgres` extension has no way to keep a prepared statement with parameters; asyncpg does.

## Fixed after this run

Four changes, each measured side by side with the build before it: 20 repeats, 32 connections, no failed requests.

| Test | Fix | Run | Times FastAPI before | After | 95% range |
|---|---|---|---|---|---|
| `upload 1 MB`, DuckDB | `83229a5` | `2026-12-26-upload-fix` | 0.85 | 1.01 | 0.95 to 1.07 |
| `upload 1 MB`, DuckDB | `e731811` | `2026-12-26-upload-content` | 0.97 | 1.27 | 1.21 to 1.56 |
| `body 1 MB`, DuckDB | `83229a5` | `2026-12-26-upload-fix` | 1.18 | 1.35 | 1.29 to 1.42 |
| `every type`, Postgres | `8a1556a` | `2026-12-26-pg-encode` | 0.91 | 1.34 | 1.17 to 1.56 |
| `every type with NULLs`, Postgres | `8a1556a` | `2026-12-26-pg-encode` | 0.87 | 1.33 | 1.19 to 1.41 |
| `delete a row`, SQLite | `95358b9` | `2026-12-26-sqlite-writes` | 0.86 | 1.77 | 1.58 to 1.85 |
| `insert a row`, SQLite | `95358b9` | `2026-12-26-sqlite-writes` | 1.38 | 2.78 | 2.64 to 2.91 |
| `update a row`, SQLite | `95358b9` | `2026-12-26-sqlite-writes` | 1.40 | 2.76 | 2.50 to 2.94 |

- `83229a5`: a check that runs before DuckDB's optimizer copied every value of a request twice more, also without any row policy. It came with `35cda5a`.
- `e731811`: DuckDB copied the whole file for each field of it that a route reads, such as `$file.filename`. `$file.content` is now a parameter of its own.
- `8a1556a`: a route that calls `encode` reset its Postgres connection after each request. It now keeps it, as other routes do.
- `95358b9`: SQLite lets one writer at a time in, and a writer that waits sleeps for longer than the write takes. Writers of one file now queue inside quackapi.
  The other four tests on that file stayed where they were, and `moves are stored` and `deleted row is gone` give the right answers.

`body 100 KB` was level with FastAPI in the same runs (0.98 to 1.01), with and without the fixes.

## The engine build

In the full run, quackapi ran inside a DuckDB that we compiled, and FastAPI used the official Python package. Both are DuckDB 2.0.0 from the same commit
(`d54cbbe3df`), but ours is slower. People load the extension into the official DuckDB, so the rig now does the same. Run `2026-12-26-engine` has quackapi
`95358b9` both ways, 20 repeats, 32 connections, no failed requests:

| Data | Test | Times FastAPI, our build | Official build | 95% range |
|---|---|---|---|---|
| DuckDB | `json` | 1.13 | 1.41 | 1.30 to 1.57 |
| DuckDB | `50 columns` | 0.97 | 1.19 | 1.13 to 1.29 |
| DuckDB | `filtered search` | 0.99 | 1.14 | 1.07 to 1.24 |
| DuckDB | `list 1000` | 1.87 | 2.14 | 1.92 to 2.26 |
| DuckDB | `join 100k` | 1.04 | 1.16 | 1.01 to 1.20 |
| DuckDB | `list 20` | 1.12 | 1.17 | 1.08 to 1.28 |
| DuckDB | `upload 1 MB` | 1.16 | 1.17 | 1.12 to 1.27 |
| DuckDB | `new connections 1000/s` | 0.99 | 1.00 | 0.89 to 1.07 |
| DuckDB | `point lookup` | 3.11 | 2.89 | 2.65 to 3.23 |
| Parquet | `50 columns` | 0.94 | 1.10 | 1.04 to 1.20 |
| Parquet | `filtered search` | 0.94 | 1.06 | 1.02 to 1.11 |
| Parquet | `join 100k` | 0.92 | 1.03 | 0.93 to 1.13 |
| Parquet | `list 1000` | 2.00 | 2.15 | 1.99 to 2.25 |
| Parquet | `list 20` | 1.06 | 1.12 | 0.99 to 1.18 |
| Parquet | `point lookup` | 1.16 | 1.17 | 1.13 to 1.23 |

The tables of the full run are still from our own build.

## What changed since the run of two days before

Run `2026-12-23-full` measured commit `3e41bd4` with the same tests, except `response 1 KB`. It counted 87 faster, 48 slower and 13 too close to call. Since
then, a route that is one `postgres_query` or `mysql_query` call hands its connection to the next request without a reset, a `sqlite_query` route
keeps the file open, and memory goes back to the system after large answers. All of that works with DuckDB's own extensions.

Times FastAPI, before and now, with 32 connections:

| Test | Postgres | SQLite | MySQL |
|---|---|---|---|
| `point lookup` | 0.77, now 1.07 | 0.58, now 1.79 | 0.31, now 0.88 |
| `response 120 B` | 0.74, now 0.98 | 0.58, now 1.51 | 0.33, now 0.79 |
| `list 20` | 0.80, now 1.12 | 0.74, now 1.62 | 0.34, now 0.78 |
| `join 20` | 0.71, now 0.72 | 0.70, now 1.44 | 0.49, now 0.82 |
| `50 columns` | 0.76, now 1.02 | 0.34, now 0.95 | 0.41, now 0.95 |
| `mixed reads` | 0.85, now 1.09 | 0.73, now 1.53 | 0.38, now 0.92 |
| `list 1000` | 2.56, now 2.85 | 3.16, now 3.25 | 0.70, now 2.50 |

Two changes in the rig matter for this comparison:

- **MySQL compression.** DuckDB's `mysql` extension compresses the connection by default and FastAPI's asyncmy never does. The older run had it on. The rig
  now attaches with `compress=false`. Next to the same build with compression on, that was 1.04 to 1.23 times as fast on small lookups and
  2.1 times on `50 columns`.
- **Uploads.** The older run's quackapi route read the file as text and FastAPI's as bytes. Both now read bytes.

The tables of the older run, and of the shorter runs between the two, are in [this file at `3321c35`](https://github.com/asubbarao/quackapi/blob/3321c35/bench/rig/RESULTS.md).

Since `f2c2ae6`, quackapi raises its Postgres and MySQL pools to two connections for each handler, so up to 64 here against FastAPI's 32. Two
quackapi servers beside FastAPI need `max_connections` above Postgres's default of 100.

## Memory

The median over all measurements, for all processes of a server.

| Data | quackapi | FastAPI |
|---|---|---|
| DuckDB | 189 MB | 642 MB |
| DuckDB, 10 million rows | 345 MB | 519 MB |
| DuckDB, writable | 157 MB | 230 MB |
| Parquet | 176 MB | 606 MB |
| Postgres | 122 MB | 323 MB |
| SQLite | 118 MB | 500 MB |
| SQLite, writable | 92 MB | 240 MB |
| MySQL | 130 MB | 445 MB |

The largest answers take more while they are sent: up to 688 MB for quackapi, on Postgres.

## Every test

"Times FastAPI" is the median of 100 paired ratios, above 1 when quackapi did better. The range is its 95% range. The
`2000/s` and `1000/s` tests send a fixed number of requests, so they are judged on 99th percentile latency. The last column is
quackapi's 99th percentile latency divided by FastAPI's, so below 1 is better.

The load generator was busy 99% of the time on quackapi's `unknown path`, so it held quackapi back there.

<details>
<summary>All 153 comparisons</summary>

| Data | Test | Connections | Times FastAPI | 95% range | Verdict | p99 latency ratio |
|---|---|---|---|---|---|---|
| DuckDB | point lookup 2000/s | 32 | 33.53 | 31.66 to 37.90 | faster | 0.03 |
| DuckDB | response 12 MB | 4 | 16.83 | 16.50 to 17.51 | faster | 0.09 |
| DuckDB | static file 100 KB | 32 | 6.55 | 6.36 to 6.69 | faster | 0.14 |
| DuckDB | unknown path | 32 | 5.06 | 4.97 to 5.15 | faster | 0.16 |
| DuckDB | response 1 MB | 32 | 4.25 | 4.19 to 4.34 | faster | 0.20 |
| DuckDB | point lookup | 1 | 4.21 | 4.13 to 4.29 | faster | 0.32 |
| DuckDB | point lookup | 32 | 3.15 | 3.06 to 3.23 | faster | 0.26 |
| DuckDB | point lookup | 256 | 3.08 | 2.97 to 3.15 | faster | 0.25 |
| DuckDB | lookup during a report | 32 | 2.60 | 2.53 to 2.74 | faster | 0.26 |
| DuckDB | api key | 32 | 2.38 | 2.34 to 2.43 | faster | 0.35 |
| DuckDB | list 1000 | 32 | 2.01 | 1.97 to 2.06 | faster | 0.38 |
| DuckDB | rejected post | 32 | 1.94 | 1.90 to 2.00 | faster | 0.33 |
| DuckDB | response 120 KB | 32 | 1.79 | 1.76 to 1.82 | faster | 0.42 |
| DuckDB | list 1000, gzip | 32 | 1.44 | 1.40 to 1.48 | faster | 0.52 |
| DuckDB | nested values | 32 | 1.42 | 1.38 to 1.45 | faster | 0.52 |
| DuckDB | mixed reads | 32 | 1.36 | 1.35 to 1.40 | faster | 0.48 |
| DuckDB | body 1 MB | 32 | 1.33 | 1.30 to 1.36 | faster | 0.68 |
| DuckDB | json | 1000 | 1.31 | 1.29 to 1.36 | faster | 0.49 |
| DuckDB | hard text | 32 | 1.27 | 1.24 to 1.30 | faster | 0.63 |
| DuckDB | json | 1 | 1.25 | 1.24 to 1.27 | faster | 0.91 |
| DuckDB | json | 256 | 1.22 | 1.19 to 1.26 | faster | 0.69 |
| DuckDB | json | 32 | 1.22 | 1.20 to 1.24 | faster | 0.51 |
| DuckDB | every type | 32 | 1.21 | 1.19 to 1.25 | faster | 0.60 |
| DuckDB | every type with NULLs | 32 | 1.21 | 1.18 to 1.24 | faster | 0.60 |
| DuckDB | plaintext | 32 | 1.19 | 1.17 to 1.22 | faster | 0.54 |
| DuckDB | aggregate 100k, crowded | 256 | 1.14 | 1.12 to 1.16 | faster | 0.73 |
| DuckDB | list 20 | 32 | 1.14 | 1.13 to 1.15 | faster | 0.64 |
| DuckDB | response 1 KB | 32 | 1.14 | 1.11 to 1.17 | faster | 0.66 |
| DuckDB | aggregate 100k | 32 | 1.13 | 1.10 to 1.14 | faster | 0.61 |
| DuckDB | join 20 | 32 | 1.13 | 1.09 to 1.15 | faster | 0.62 |
| DuckDB | response 12 KB | 32 | 1.13 | 1.11 to 1.16 | faster | 0.60 |
| DuckDB | response 120 B | 32 | 1.13 | 1.10 to 1.15 | faster | 0.66 |
| DuckDB | vectors | 32 | 1.12 | 1.10 to 1.15 | faster | 0.68 |
| DuckDB | filtered search | 32 | 1.09 | 1.06 to 1.10 | faster | 0.64 |
| DuckDB | join 100k | 32 | 1.08 | 1.05 to 1.10 | faster | 0.63 |
| DuckDB | json beside 100 idle clients | 32 | 1.07 | 1.05 to 1.10 | faster | 0.93 |
| DuckDB | event stream | 2 | 1.06 | 1.05 to 1.10 | faster | 1.31 |
| DuckDB | validated post | 32 | 1.06 | 1.03 to 1.08 | faster | 0.59 |
| DuckDB | 50 columns | 32 | 1.05 | 1.03 to 1.07 | faster | 0.66 |
| DuckDB | body 1 KB | 32 | 1.04 | 1.02 to 1.07 | faster | 0.62 |
| DuckDB | new connections 1000/s | 32 | 0.97 | 0.95 to 0.99 | slower | 1.03 |
| DuckDB | body 100 KB | 32 | 0.89 | 0.87 to 0.92 | slower | 0.78 |
| DuckDB | upload 1 MB | 32 | 0.80 | 0.78 to 0.82 | slower | 1.11 |
| DuckDB, 10M rows | lookup in 10 million rows | 32 | 2.27 | 2.23 to 2.31 | faster | 0.40 |
| DuckDB, writable | lookup, nothing writing | 32 | 6.05 | 5.92 to 6.14 | faster | 0.14 |
| DuckDB, writable | lookup during 200 writes/s | 32 | 5.58 | 5.47 to 5.65 | faster | 0.38 |
| DuckDB, writable | insert 1000 rows | 32 | 2.61 | 2.58 to 2.65 | faster | 0.64 |
| DuckDB, writable | update 5 hot rows | 32 | 2.20 | 2.18 to 2.23 | faster | 0.95 |
| DuckDB, writable | insert a row | 32 | 1.67 | 1.65 to 1.70 | faster | 1.00 |
| DuckDB, writable | update a row | 32 | 1.35 | 1.34 to 1.36 | faster | 1.24 |
| DuckDB, writable | delete a row | 32 | 1.31 | 1.29 to 1.33 | faster | 1.18 |
| Parquet | response 12 MB | 4 | 15.40 | 14.95 to 15.66 | faster | 0.10 |
| Parquet | response 1 MB | 32 | 2.97 | 2.90 to 3.02 | faster | 0.30 |
| Parquet | response 120 KB | 32 | 2.06 | 2.00 to 2.09 | faster | 0.37 |
| Parquet | list 1000 | 32 | 2.01 | 1.98 to 2.05 | faster | 0.39 |
| Parquet | point lookup 2000/s | 32 | 1.92 | 1.78 to 2.22 | faster | 0.52 |
| Parquet | point lookup | 1 | 1.50 | 1.47 to 1.52 | faster | 0.68 |
| Parquet | list 1000, gzip | 32 | 1.47 | 1.43 to 1.52 | faster | 0.53 |
| Parquet | nested values | 32 | 1.29 | 1.24 to 1.31 | faster | 0.61 |
| Parquet | every type | 32 | 1.20 | 1.17 to 1.21 | faster | 0.63 |
| Parquet | point lookup | 256 | 1.19 | 1.16 to 1.21 | faster | 0.60 |
| Parquet | point lookup | 32 | 1.19 | 1.17 to 1.22 | faster | 0.66 |
| Parquet | response 12 KB | 32 | 1.19 | 1.16 to 1.22 | faster | 0.65 |
| Parquet | every type with NULLs | 32 | 1.18 | 1.15 to 1.21 | faster | 0.64 |
| Parquet | vectors | 32 | 1.16 | 1.14 to 1.19 | faster | 0.64 |
| Parquet | lookup during a report | 32 | 1.13 | 1.09 to 1.19 | faster | 0.61 |
| Parquet | mixed reads | 32 | 1.13 | 1.09 to 1.15 | faster | 0.56 |
| Parquet | response 1 KB | 32 | 1.11 | 1.07 to 1.14 | faster | 0.68 |
| Parquet | list 20 | 32 | 1.10 | 1.07 to 1.12 | faster | 0.68 |
| Parquet | hard text | 32 | 1.09 | 1.07 to 1.12 | faster | 0.70 |
| Parquet | response 120 B | 32 | 1.08 | 1.06 to 1.11 | faster | 0.70 |
| Parquet | aggregate 100k | 32 | 1.07 | 1.05 to 1.09 | faster | 0.67 |
| Parquet | join 20 | 32 | 1.07 | 1.05 to 1.10 | faster | 0.69 |
| Parquet | join 100k | 32 | 0.99 | 0.96 to 1.01 | too close to call | 0.67 |
| Parquet | 50 columns | 32 | 0.96 | 0.94 to 0.99 | slower | 0.72 |
| Parquet | filtered search | 32 | 0.94 | 0.92 to 0.97 | slower | 0.68 |
| Postgres | response 1 MB | 32 | 3.86 | 3.77 to 3.91 | faster | 0.33 |
| Postgres | response 12 MB | 4 | 3.57 | 3.49 to 3.66 | faster | 0.31 |
| Postgres | response 120 KB | 32 | 3.00 | 2.95 to 3.05 | faster | 0.42 |
| Postgres | list 1000 | 32 | 2.85 | 2.76 to 2.93 | faster | 0.42 |
| Postgres | response 12 KB | 32 | 1.58 | 1.55 to 1.63 | faster | 0.72 |
| Postgres | json | 1000 | 1.33 | 1.31 to 1.37 | faster | 0.47 |
| Postgres | list 1000, gzip | 32 | 1.33 | 1.30 to 1.35 | faster | 0.96 |
| Postgres | json | 1 | 1.30 | 1.28 to 1.33 | faster | 0.87 |
| Postgres | json | 256 | 1.24 | 1.22 to 1.27 | faster | 0.66 |
| Postgres | json | 32 | 1.21 | 1.18 to 1.23 | faster | 0.51 |
| Postgres | point lookup 2000/s | 32 | 1.16 | 1.13 to 1.19 | faster | 0.86 |
| Postgres | list 20 | 32 | 1.12 | 1.11 to 1.15 | faster | 1.06 |
| Postgres | point lookup | 1 | 1.12 | 1.09 to 1.14 | faster | 0.90 |
| Postgres | hard text | 32 | 1.10 | 1.07 to 1.13 | faster | 1.06 |
| Postgres | response 1 KB | 32 | 1.10 | 1.07 to 1.12 | faster | 0.99 |
| Postgres | mixed reads | 32 | 1.09 | 1.05 to 1.11 | faster | 0.74 |
| Postgres | point lookup | 256 | 1.09 | 1.07 to 1.12 | faster | 0.44 |
| Postgres | point lookup | 32 | 1.07 | 1.04 to 1.10 | faster | 1.04 |
| Postgres | 50 columns | 32 | 1.02 | 0.99 to 1.05 | too close to call | 1.32 |
| Postgres | insert | 32 | 1.00 | 0.98 to 1.02 | too close to call | 1.19 |
| Postgres | aggregate 100k | 32 | 0.99 | 0.96 to 1.01 | too close to call | 0.80 |
| Postgres | join 100k | 32 | 0.99 | 0.98 to 1.02 | too close to call | 0.78 |
| Postgres | filtered search | 32 | 0.98 | 0.97 to 1.00 | too close to call | 1.01 |
| Postgres | response 120 B | 32 | 0.98 | 0.97 to 1.00 | too close to call | 1.08 |
| Postgres | lookup during a report | 32 | 0.92 | 0.91 to 0.95 | slower | 1.46 |
| Postgres | every type | 32 | 0.90 | 0.88 to 0.93 | slower | 1.31 |
| Postgres | every type with NULLs | 32 | 0.90 | 0.88 to 0.92 | slower | 1.24 |
| Postgres | join 20 | 32 | 0.72 | 0.71 to 0.75 | slower | 1.50 |
| SQLite | response 12 MB | 4 | 13.47 | 13.12 to 13.89 | faster | 0.11 |
| SQLite | response 1 MB | 32 | 4.83 | 4.70 to 4.95 | faster | 0.17 |
| SQLite | response 120 KB | 32 | 3.38 | 3.35 to 3.50 | faster | 0.23 |
| SQLite | point lookup 2000/s | 32 | 3.29 | 3.03 to 3.46 | faster | 0.30 |
| SQLite | list 1000 | 32 | 3.25 | 3.18 to 3.32 | faster | 0.24 |
| SQLite | point lookup | 1 | 2.93 | 2.85 to 2.99 | faster | 0.41 |
| SQLite | response 12 KB | 32 | 2.25 | 2.18 to 2.27 | faster | 0.23 |
| SQLite | point lookup | 256 | 1.88 | 1.85 to 1.91 | faster | 0.31 |
| SQLite | point lookup | 32 | 1.79 | 1.74 to 1.84 | faster | 0.44 |
| SQLite | response 1 KB | 32 | 1.63 | 1.58 to 1.68 | faster | 0.50 |
| SQLite | list 20 | 32 | 1.62 | 1.58 to 1.68 | faster | 0.49 |
| SQLite | list 1000, gzip | 32 | 1.59 | 1.54 to 1.63 | faster | 0.50 |
| SQLite | mixed reads | 32 | 1.53 | 1.49 to 1.57 | faster | 0.39 |
| SQLite | response 120 B | 32 | 1.51 | 1.46 to 1.54 | faster | 0.51 |
| SQLite | hard text | 32 | 1.49 | 1.46 to 1.55 | faster | 0.56 |
| SQLite | join 20 | 32 | 1.44 | 1.42 to 1.47 | faster | 0.56 |
| SQLite | aggregate 100k | 32 | 1.03 | 1.01 to 1.06 | faster | 0.63 |
| SQLite | filtered search | 32 | 1.03 | 1.01 to 1.06 | faster | 0.65 |
| SQLite | lookup during a report | 32 | 1.03 | 0.91 to 1.12 | too close to call | 0.71 |
| SQLite | join 100k | 32 | 0.98 | 0.95 to 1.00 | slower | 0.89 |
| SQLite | 50 columns | 32 | 0.95 | 0.94 to 0.97 | slower | 0.84 |
| SQLite, writable | update 5 hot rows | 32 | 3.96 | 3.84 to 4.08 | faster | 0.09 |
| SQLite, writable | lookup during 200 writes/s | 32 | 1.80 | 1.75 to 1.85 | faster | 0.42 |
| SQLite, writable | lookup, nothing writing | 32 | 1.77 | 1.76 to 1.82 | faster | 0.41 |
| SQLite, writable | insert a row | 32 | 1.49 | 1.46 to 1.52 | faster | 0.55 |
| SQLite, writable | update a row | 32 | 1.43 | 1.37 to 1.45 | faster | 0.55 |
| SQLite, writable | insert 1000 rows | 32 | 1.26 | 1.21 to 1.28 | faster | 0.44 |
| SQLite, writable | delete a row | 32 | 0.92 | 0.88 to 0.94 | slower | 0.88 |
| MySQL | response 12 MB | 4 | 4.49 | 4.40 to 4.54 | faster | 0.23 |
| MySQL | response 1 MB | 32 | 3.91 | 3.78 to 3.98 | faster | 0.29 |
| MySQL | response 120 KB | 32 | 2.91 | 2.83 to 2.99 | faster | 0.43 |
| MySQL | list 1000 | 32 | 2.50 | 2.44 to 2.55 | faster | 0.51 |
| MySQL | response 12 KB | 32 | 1.39 | 1.36 to 1.42 | faster | 0.66 |
| MySQL | list 1000, gzip | 32 | 1.18 | 1.16 to 1.21 | faster | 0.98 |
| MySQL | point lookup | 1 | 1.18 | 1.14 to 1.23 | faster | 0.90 |
| MySQL | filtered search | 32 | 1.01 | 1.00 to 1.03 | too close to call | 0.65 |
| MySQL | join 100k | 32 | 1.01 | 0.97 to 1.03 | too close to call | 0.99 |
| MySQL | aggregate 100k | 32 | 0.99 | 0.98 to 1.03 | too close to call | 0.98 |
| MySQL | point lookup | 256 | 0.96 | 0.95 to 0.99 | slower | 0.13 |
| MySQL | 50 columns | 32 | 0.95 | 0.92 to 0.98 | slower | 0.99 |
| MySQL | point lookup 2000/s | 32 | 0.95 | 0.92 to 0.97 | slower | 1.05 |
| MySQL | hard text | 32 | 0.94 | 0.92 to 0.96 | slower | 0.94 |
| MySQL | mixed reads | 32 | 0.92 | 0.90 to 0.96 | slower | 0.96 |
| MySQL | lookup during a report | 32 | 0.90 | 0.88 to 0.91 | slower | 1.10 |
| MySQL | response 1 KB | 32 | 0.89 | 0.87 to 0.90 | slower | 0.79 |
| MySQL | point lookup | 32 | 0.88 | 0.86 to 0.89 | slower | 0.78 |
| MySQL | join 20 | 32 | 0.82 | 0.81 to 0.86 | slower | 1.04 |
| MySQL | response 120 B | 32 | 0.79 | 0.77 to 0.80 | slower | 0.82 |
| MySQL | list 20 | 32 | 0.78 | 0.73 to 0.83 | slower | 1.58 |

</details>

## Why earlier numbers looked better

The benchmarks in PRs 72 and 73 gave FastAPI one process, so it could use one core of the four, while quackapi could use all of them. Here
both get the same two cores, and FastAPI gets a process for each.

## Worth doing next

1. Run everything 100 times on the official DuckDB, with the fixes above.
2. Profile `list 20` on MySQL (0.78). The larger gap, `join 20` on Postgres (0.72), needs prepared statements in the `postgres` extension.
3. Repeat on a larger machine with the load generator on a second one. Here the generator limits the fastest test.
