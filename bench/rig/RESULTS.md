# Results: quackapi against FastAPI, 100 repeats

Run `2026-12-23-full`: 148 comparisons over seven sets of data, 100 repeats each, 29,600 measurements of one second after half
a second of warmup. No request failed. quackapi was commit `3e41bd4` (PR 113). FastAPI was 0.168.4 on uvicorn 0.58.0 with
uvloop. Everything ran on one four-core cloud machine (Xeon at 2.1 GHz), so treat the numbers as preliminary. The
[README](README.md) says how the rig works, what is the same on both sides and what cannot be.

| Data | quackapi faster | FastAPI faster | Too close to call |
|---|---|---|---|
| DuckDB | 36 | 4 | 2 |
| DuckDB, 10 million rows | 1 | 0 | 0 |
| DuckDB, writable | 7 | 0 | 0 |
| Parquet | 21 | 1 | 2 |
| Postgres | 10 | 13 | 4 |
| SQLite | 8 | 10 | 2 |
| SQLite, writable | 2 | 5 | 0 |
| MySQL | 2 | 15 | 3 |
| All | 87 | 48 | 13 |

Newer code has closed most of what FastAPI led: the next two sections have the numbers, for DuckDB and for the other databases.

## Newer code, on the tests that trailed

Runs `2026-12-24-main` (20 repeats) and `2026-12-24-upload` (40 repeats): main at `bec1ede` and the build above, on the
same servers in the same repeats. The first column is the first 100-repeat run, `2026-12-23-100x`, on commit `1407e7a`.
Every number is times FastAPI on DuckDB, with 32 connections (2 for the event stream).

| Test | `1407e7a` | `3e41bd4` | main | 95% range on main | Verdict on main |
|---|---|---|---|---|---|
| `upload 1 MB`, read as text | 0.75 | 0.73 | 0.85 | 0.82 to 0.90 | slower |
| `upload 1 MB`, read as bytes | | 0.92 | 1.12 | 1.07 to 1.17 | faster |
| `event stream` | 1.16 | 0.82 | 1.27 | 1.16 to 1.36 | faster |
| `validated post` | 0.81 | 0.87 | 1.14 | 1.03 to 1.27 | faster |
| `body 1 KB` | 0.85 | 0.96 | 1.18 | 1.05 to 1.36 | faster |
| `body 100 KB` | 0.62 | 0.89 | 1.03 | 0.97 to 1.09 | too close to call |
| `body 1 MB` | 0.72 | 1.21 | 1.33 | 1.29 to 1.41 | faster |
| `json` | 0.98 | 1.13 | 1.29 | 1.21 to 1.47 | faster |
| `point lookup` | 3.28 | 3.01 | 3.20 | 2.99 to 3.51 | faster |

The `3e41bd4` column is from the full run, except for uploads read as bytes, which only the newer run has.

The upload route changed between those runs. FastAPI's reads the file as bytes. quackapi's asked for text (`$file::VARCHAR`),
so it also checked a megabyte of UTF-8 and would have refused a file that is not text. `generate.sql` now writes
`PARAM file UPLOAD` for an `UploadFile`, which takes the bytes as they are. The full run used the text route.

## Postgres, SQLite and MySQL since then

FastAPI led most of the small queries on these in the full run. Three changes in quackapi closed most of that gap: a route
that is one `postgres_query` or `mysql_query` call hands its connection to the next request without a reset, a `sqlite_query`
route keeps the file open, and memory goes back to the system after large answers. They work with DuckDB's own extensions.

| Data | Commit | Repeats | Run | quackapi faster | FastAPI faster | Too close to call |
|---|---|---|---|---|---|---|
| Postgres | `f2c2ae6` | 10 | `2026-12-25-f2c2ae6` | 11 | 1 | 16 |
| MySQL | `f2c2ae6` | 10 | `2026-12-25-f2c2ae6` | 6 | 3 | 12 |
| SQLite, both sets | `55c5a14` | 15 | `2026-12-25-sqlite` | 24 | 0 | 4 |

No request failed. With 10 repeats the ranges are wide, so more tests are too close to call than 100 repeats would leave.

Times FastAPI, in the full run and now:

| Test, 32 connections | Postgres | SQLite | MySQL |
|---|---|---|---|
| `point lookup` | 0.77, now 1.10 | 0.58, now 1.94 | 0.31, now 0.96 |
| `response 120 B` | 0.74, now 0.99 | 0.58, now 1.62 | 0.33, now 0.82 |
| `list 20` | 0.80, now 1.12 | 0.74, now 1.74 | 0.34, now 0.73 |
| `join 20` | 0.71, now 0.66 | 0.70, now 1.53 | 0.49, now 0.81 |
| `50 columns` | 0.76, now 1.03 | 0.34, now 1.02 | 0.41, now 0.99 |

- **MySQL compression.** DuckDB's `mysql` extension compresses the connection by default and FastAPI's asyncmy never does. The full
  run had it on. The rig now attaches with `compress=false`. Next to the same build with compression on, that was 1.04 to 1.23 times as
  fast on small lookups and 2.1 times on `50 columns`.
- **Pool size.** Since `f2c2ae6`, quackapi raises its Postgres and MySQL pools to two connections for each handler, so up to 64 here against
  FastAPI's 32. Two quackapi servers beside FastAPI need `max_connections` above Postgres's default of 100.
- **A slowdown that this run caught.** Between `89fc3f9` and `f2c2ae6`, the connections that wait for the fast routes could fill the whole pool. A
  route over an attached Postgres table then fell from about 2,800 to 320 requests a second. `f2c2ae6` has the fix: 2,601 before such a load and 2,549 after it.

<details>
<summary>All 77 comparisons</summary>

| Data | Test | Connections | Times FastAPI | 95% range | Verdict | p99 latency ratio |
|---|---|---|---|---|---|---|
| Postgres | response 1 MB | 32 | 3.91 | 3.43 to 4.33 | faster | 0.31 |
| Postgres | response 12 MB | 4 | 3.74 | 3.25 to 4.23 | faster | 0.33 |
| Postgres | list 1000 | 32 | 2.98 | 2.52 to 3.23 | faster | 0.37 |
| Postgres | response 120 KB | 32 | 2.85 | 2.46 to 3.31 | faster | 0.47 |
| Postgres | response 12 KB | 32 | 1.60 | 1.48 to 1.73 | faster | 0.79 |
| Postgres | point lookup 2000/s | 32 | 1.39 | 1.13 to 4.15 | faster | 0.72 |
| Postgres | list 1000, gzip | 32 | 1.38 | 1.28 to 1.63 | faster | 0.90 |
| Postgres | json | 1000 | 1.32 | 1.06 to 1.50 | faster | 0.55 |
| Postgres | json | 1 | 1.31 | 1.21 to 1.41 | faster | 0.82 |
| Postgres | json | 32 | 1.30 | 1.17 to 1.37 | faster | 0.46 |
| Postgres | json | 256 | 1.24 | 1.14 to 1.50 | faster | 0.68 |
| Postgres | every type | 32 | 1.19 | 0.88 to 1.35 | too close to call | 1.13 |
| Postgres | response 1 KB | 32 | 1.17 | 0.92 to 1.23 | too close to call | 0.97 |
| Postgres | mixed reads | 32 | 1.14 | 0.97 to 1.23 | too close to call | 0.75 |
| Postgres | list 20 | 32 | 1.12 | 0.95 to 1.25 | too close to call | 1.00 |
| Postgres | point lookup | 32 | 1.10 | 0.82 to 1.23 | too close to call | 1.00 |
| Postgres | every type with NULLs | 32 | 1.09 | 0.94 to 1.26 | too close to call | 1.01 |
| Postgres | hard text | 32 | 1.09 | 0.96 to 1.25 | too close to call | 1.10 |
| Postgres | point lookup | 1 | 1.04 | 0.99 to 1.38 | too close to call | 1.00 |
| Postgres | 50 columns | 32 | 1.03 | 0.90 to 1.13 | too close to call | 1.37 |
| Postgres | point lookup | 256 | 1.02 | 0.93 to 1.27 | too close to call | 0.51 |
| Postgres | join 100k | 32 | 1.01 | 0.81 to 1.14 | too close to call | 0.81 |
| Postgres | aggregate 100k | 32 | 1.00 | 0.84 to 1.09 | too close to call | 0.78 |
| Postgres | filtered search | 32 | 0.99 | 0.92 to 1.16 | too close to call | 0.95 |
| Postgres | response 120 B | 32 | 0.99 | 0.67 to 1.12 | too close to call | 1.16 |
| Postgres | lookup during a report | 32 | 0.94 | 0.87 to 1.35 | too close to call | 1.27 |
| Postgres | insert | 32 | 0.93 | 0.85 to 1.06 | too close to call | 1.20 |
| Postgres | join 20 | 32 | 0.66 | 0.50 to 0.79 | slower | 1.80 |
| SQLite | response 12 MB | 4 | 14.13 | 6.81 to 14.68 | faster | 0.10 |
| SQLite | response 1 MB | 32 | 4.93 | 4.66 to 5.52 | faster | 0.16 |
| SQLite | response 120 KB | 32 | 3.46 | 3.24 to 3.76 | faster | 0.22 |
| SQLite | list 1000 | 32 | 3.33 | 3.22 to 3.71 | faster | 0.21 |
| SQLite | point lookup | 1 | 3.29 | 3.13 to 3.84 | faster | 0.31 |
| SQLite | point lookup 2000/s | 32 | 3.10 | 2.79 to 4.32 | faster | 0.32 |
| SQLite | response 12 KB | 32 | 2.28 | 2.12 to 2.48 | faster | 0.19 |
| SQLite | point lookup | 256 | 1.98 | 1.88 to 2.15 | faster | 0.30 |
| SQLite | point lookup | 32 | 1.94 | 1.72 to 2.12 | faster | 0.37 |
| SQLite | response 1 KB | 32 | 1.75 | 1.67 to 1.88 | faster | 0.48 |
| SQLite | list 20 | 32 | 1.74 | 1.57 to 1.84 | faster | 0.52 |
| SQLite | list 1000, gzip | 32 | 1.65 | 1.55 to 1.81 | faster | 0.48 |
| SQLite | mixed reads | 32 | 1.62 | 1.55 to 1.80 | faster | 0.36 |
| SQLite | response 120 B | 32 | 1.62 | 1.41 to 1.70 | faster | 0.52 |
| SQLite | hard text | 32 | 1.57 | 1.49 to 1.76 | faster | 0.54 |
| SQLite | join 20 | 32 | 1.53 | 1.41 to 1.60 | faster | 0.56 |
| SQLite | filtered search | 32 | 1.08 | 1.03 to 1.15 | faster | 0.64 |
| SQLite | lookup during a report | 32 | 1.07 | 0.65 to 1.35 | too close to call | 0.82 |
| SQLite | aggregate 100k | 32 | 1.05 | 1.03 to 1.15 | faster | 0.61 |
| SQLite | 50 columns | 32 | 1.02 | 0.98 to 1.11 | too close to call | 0.82 |
| SQLite | join 100k | 32 | 0.97 | 0.95 to 1.03 | too close to call | 0.87 |
| SQLite, writable | update 5 hot rows | 32 | 4.35 | 3.83 to 4.78 | faster | 0.08 |
| SQLite, writable | lookup during 200 writes/s | 32 | 2.01 | 1.90 to 2.20 | faster | 0.34 |
| SQLite, writable | lookup, nothing writing | 32 | 1.91 | 1.78 to 1.99 | faster | 0.46 |
| SQLite, writable | update a row | 32 | 1.40 | 1.30 to 1.60 | faster | 0.55 |
| SQLite, writable | insert a row | 32 | 1.35 | 1.29 to 1.52 | faster | 0.58 |
| SQLite, writable | insert 1000 rows | 32 | 1.29 | 1.15 to 1.44 | faster | 0.37 |
| SQLite, writable | delete a row | 32 | 0.99 | 0.79 to 1.07 | too close to call | 0.78 |
| MySQL | response 12 MB | 4 | 4.56 | 3.73 to 5.46 | faster | 0.25 |
| MySQL | response 1 MB | 32 | 3.82 | 2.58 to 4.15 | faster | 0.29 |
| MySQL | response 120 KB | 32 | 2.79 | 2.40 to 3.13 | faster | 0.46 |
| MySQL | list 1000 | 32 | 2.53 | 1.85 to 4.99 | faster | 0.49 |
| MySQL | response 12 KB | 32 | 1.38 | 1.29 to 1.47 | faster | 0.72 |
| MySQL | point lookup | 1 | 1.24 | 0.98 to 1.48 | too close to call | 0.96 |
| MySQL | list 1000, gzip | 32 | 1.18 | 1.12 to 1.35 | faster | 0.99 |
| MySQL | point lookup 2000/s | 32 | 1.05 | 0.74 to 2.77 | too close to call | 0.95 |
| MySQL | join 100k | 32 | 1.03 | 0.86 to 1.22 | too close to call | 0.97 |
| MySQL | 50 columns | 32 | 0.99 | 0.88 to 1.28 | too close to call | 0.88 |
| MySQL | filtered search | 32 | 0.99 | 0.96 to 1.24 | too close to call | 0.63 |
| MySQL | aggregate 100k | 32 | 0.97 | 0.90 to 1.28 | too close to call | 1.04 |
| MySQL | mixed reads | 32 | 0.96 | 0.69 to 1.06 | too close to call | 1.04 |
| MySQL | point lookup | 32 | 0.96 | 0.90 to 1.24 | too close to call | 0.74 |
| MySQL | point lookup | 256 | 0.95 | 0.86 to 1.05 | too close to call | 0.15 |
| MySQL | hard text | 32 | 0.94 | 0.86 to 1.06 | too close to call | 0.92 |
| MySQL | lookup during a report | 32 | 0.92 | 0.90 to 1.03 | too close to call | 1.03 |
| MySQL | response 1 KB | 32 | 0.88 | 0.82 to 0.97 | slower | 0.76 |
| MySQL | response 120 B | 32 | 0.82 | 0.71 to 0.94 | slower | 0.79 |
| MySQL | join 20 | 32 | 0.81 | 0.65 to 0.87 | slower | 1.20 |
| MySQL | list 20 | 32 | 0.73 | 0.71 to 1.05 | too close to call | 1.72 |

</details>

## Why FastAPI led in the full run

The large answers show the other side of each of these: once there is enough JSON to write, quackapi leads on every store.

- **Small Postgres queries.** For each query with parameters, DuckDB's `postgres` extension sends a parse, a second parse, a bind with
  its execute, and `DISCARD ALL`. asyncpg keeps its prepared statement and sends one round trip.
- **MySQL.** DuckDB's `mysql` extension sends seven statements for each query.
- **Small SQLite answers.** DuckDB's `sqlite` extension opens and closes the file for each query. Python's `sqlite3` keeps it open.
- **50 columns on SQLite** (0.34). DuckDB planned the route's `COLUMNS('pattern')` list again for every request. `c6bb373` skips that.

## Memory

The median over all measurements of the full run, for all processes of a server.

| Data | quackapi | FastAPI |
|---|---|---|
| DuckDB | 453 MB | 619 MB |
| DuckDB, 10 million rows | 340 MB | 521 MB |
| DuckDB, writable | 158 MB | 231 MB |
| Parquet | 383 MB | 588 MB |
| SQLite | 313 MB | 501 MB |
| SQLite, writable | 87 MB | 233 MB |
| Postgres | 685 MB | 321 MB |
| MySQL | 573 MB | 432 MB |

On `f2c2ae6`, which gives memory back after large answers, it is 121 MB against 334 MB on Postgres and 130 MB against 418 MB on MySQL.
The largest answers still take more while they are sent: up to 569 MB on Postgres.

In an earlier load of two minutes with mixed reads, on PR 101, no request failed. Memory grew by 73 MB for quackapi and 110 MB for
FastAPI on DuckDB, and by 1 MB or less for both on Postgres. That test ran once.

## Every test of the full run

"Times FastAPI" is the median of 100 paired ratios, above 1 when quackapi did better. The range is its 95% range. The two
`2000/s` and `1000/s` tests send a fixed number of requests, so they are judged on 99th percentile latency. The last column is
quackapi's 99th percentile latency divided by FastAPI's, so below 1 is better.

The load generator was busy 95% of the time on quackapi's `unknown path`, so it may have held quackapi back there.

<details>
<summary>All 148 comparisons</summary>

| Data | Test | Connections | Times FastAPI | 95% range | Verdict | p99 latency ratio |
|---|---|---|---|---|---|---|
| DuckDB | point lookup 2000/s | 32 | 93.05 | 86.75 to 98.63 | faster | 0.01 |
| DuckDB | response 12 MB | 4 | 14.29 | 9.34 to 17.44 | faster | 0.10 |
| DuckDB | static file 100 KB | 32 | 6.89 | 6.73 to 7.07 | faster | 0.13 |
| DuckDB | unknown path | 32 | 5.07 | 4.85 to 5.17 | faster | 0.20 |
| DuckDB | response 1 MB | 32 | 4.29 | 4.14 to 4.44 | faster | 0.24 |
| DuckDB | point lookup | 1 | 3.59 | 3.46 to 3.68 | faster | 0.34 |
| DuckDB | point lookup | 256 | 3.07 | 2.99 to 3.14 | faster | 0.29 |
| DuckDB | point lookup | 32 | 3.01 | 2.89 to 3.10 | faster | 0.28 |
| DuckDB | lookup during a report | 32 | 2.45 | 2.38 to 2.50 | faster | 0.30 |
| DuckDB | api key | 32 | 2.31 | 2.26 to 2.34 | faster | 0.37 |
| DuckDB | list 1000 | 32 | 2.18 | 2.14 to 2.21 | faster | 0.37 |
| DuckDB | response 120 KB | 32 | 1.93 | 1.89 to 2.00 | faster | 0.40 |
| DuckDB | rejected post | 32 | 1.76 | 1.71 to 1.82 | faster | 0.43 |
| DuckDB | list 1000, gzip | 32 | 1.55 | 1.50 to 1.58 | faster | 0.52 |
| DuckDB | nested values | 32 | 1.52 | 1.47 to 1.56 | faster | 0.52 |
| DuckDB | mixed reads | 32 | 1.44 | 1.39 to 1.48 | faster | 0.45 |
| DuckDB | hard text | 32 | 1.33 | 1.30 to 1.36 | faster | 0.60 |
| DuckDB | json | 1000 | 1.31 | 1.27 to 1.35 | faster | 0.55 |
| DuckDB | every type | 32 | 1.28 | 1.25 to 1.33 | faster | 0.58 |
| DuckDB | every type with NULLs | 32 | 1.27 | 1.24 to 1.30 | faster | 0.59 |
| DuckDB | body 1 MB | 32 | 1.21 | 1.18 to 1.24 | faster | 0.73 |
| DuckDB | list 20 | 32 | 1.20 | 1.16 to 1.23 | faster | 0.64 |
| DuckDB | response 12 KB | 32 | 1.18 | 1.15 to 1.21 | faster | 0.63 |
| DuckDB | aggregate 100k | 32 | 1.17 | 1.14 to 1.20 | faster | 0.62 |
| DuckDB | join 20 | 32 | 1.17 | 1.15 to 1.21 | faster | 0.61 |
| DuckDB | vectors | 32 | 1.17 | 1.14 to 1.20 | faster | 0.69 |
| DuckDB | response 120 B | 32 | 1.16 | 1.11 to 1.19 | faster | 0.66 |
| DuckDB | aggregate 100k, crowded | 256 | 1.15 | 1.14 to 1.18 | faster | 0.77 |
| DuckDB | json beside 100 idle clients | 32 | 1.15 | 1.09 to 1.20 | faster | 0.87 |
| DuckDB | json | 256 | 1.14 | 1.12 to 1.16 | faster | 0.77 |
| DuckDB | json | 1 | 1.14 | 1.10 to 1.17 | faster | 0.92 |
| DuckDB | filtered search | 32 | 1.13 | 1.10 to 1.16 | faster | 0.66 |
| DuckDB | join 100k | 32 | 1.13 | 1.11 to 1.16 | faster | 0.65 |
| DuckDB | json | 32 | 1.13 | 1.10 to 1.16 | faster | 0.68 |
| DuckDB | 50 columns | 32 | 1.11 | 1.08 to 1.14 | faster | 0.65 |
| DuckDB | plaintext | 32 | 1.08 | 1.04 to 1.11 | faster | 0.71 |
| DuckDB | new connections 1000/s | 32 | 0.98 | 0.94 to 1.03 | too close to call | 1.02 |
| DuckDB | body 1 KB | 32 | 0.96 | 0.93 to 1.00 | too close to call | 0.79 |
| DuckDB | body 100 KB | 32 | 0.89 | 0.87 to 0.92 | slower | 0.72 |
| DuckDB | validated post | 32 | 0.87 | 0.84 to 0.90 | slower | 0.83 |
| DuckDB | event stream | 2 | 0.82 | 0.80 to 0.85 | slower | 1.44 |
| DuckDB | upload 1 MB | 32 | 0.73 | 0.70 to 0.74 | slower | 1.10 |
| DuckDB, 10M rows | lookup in 10 million rows | 32 | 2.30 | 2.23 to 2.37 | faster | 0.60 |
| DuckDB, writable | lookup, nothing writing | 32 | 5.60 | 5.38 to 5.77 | faster | 0.17 |
| DuckDB, writable | lookup during 200 writes/s | 32 | 4.74 | 4.54 to 4.85 | faster | 0.42 |
| DuckDB, writable | insert 1000 rows | 32 | 3.20 | 3.16 to 3.26 | faster | 0.48 |
| DuckDB, writable | insert a row | 32 | 1.45 | 1.41 to 1.50 | faster | 1.07 |
| DuckDB, writable | update 5 hot rows | 32 | 1.42 | 1.38 to 1.46 | faster | 0.92 |
| DuckDB, writable | update a row | 32 | 1.29 | 1.27 to 1.32 | faster | 1.20 |
| DuckDB, writable | delete a row | 32 | 1.19 | 1.17 to 1.22 | faster | 1.21 |
| Parquet | response 12 MB | 4 | 15.14 | 9.09 to 16.02 | faster | 0.11 |
| Parquet | response 1 MB | 32 | 3.18 | 3.08 to 3.26 | faster | 0.34 |
| Parquet | response 120 KB | 32 | 2.14 | 2.09 to 2.18 | faster | 0.36 |
| Parquet | list 1000 | 32 | 2.10 | 2.06 to 2.18 | faster | 0.37 |
| Parquet | point lookup | 1 | 1.61 | 1.58 to 1.63 | faster | 0.66 |
| Parquet | list 1000, gzip | 32 | 1.54 | 1.51 to 1.57 | faster | 0.51 |
| Parquet | point lookup 2000/s | 32 | 1.37 | 1.33 to 1.45 | faster | 0.73 |
| Parquet | nested values | 32 | 1.34 | 1.32 to 1.38 | faster | 0.58 |
| Parquet | response 12 KB | 32 | 1.29 | 1.26 to 1.31 | faster | 0.61 |
| Parquet | point lookup | 32 | 1.28 | 1.25 to 1.30 | faster | 0.63 |
| Parquet | point lookup | 256 | 1.28 | 1.24 to 1.31 | faster | 0.68 |
| Parquet | every type | 32 | 1.24 | 1.20 to 1.26 | faster | 0.61 |
| Parquet | lookup during a report | 32 | 1.22 | 1.19 to 1.27 | faster | 0.60 |
| Parquet | every type with NULLs | 32 | 1.21 | 1.18 to 1.23 | faster | 0.62 |
| Parquet | mixed reads | 32 | 1.18 | 1.15 to 1.21 | faster | 0.57 |
| Parquet | list 20 | 32 | 1.17 | 1.14 to 1.20 | faster | 0.62 |
| Parquet | hard text | 32 | 1.14 | 1.12 to 1.17 | faster | 0.68 |
| Parquet | response 120 B | 32 | 1.14 | 1.11 to 1.15 | faster | 0.66 |
| Parquet | join 20 | 32 | 1.12 | 1.11 to 1.16 | faster | 0.65 |
| Parquet | vectors | 32 | 1.12 | 1.09 to 1.14 | faster | 0.68 |
| Parquet | aggregate 100k | 32 | 1.11 | 1.09 to 1.13 | faster | 0.66 |
| Parquet | join 100k | 32 | 1.00 | 0.98 to 1.03 | too close to call | 0.67 |
| Parquet | filtered search | 32 | 0.98 | 0.96 to 1.02 | too close to call | 0.66 |
| Parquet | 50 columns | 32 | 0.97 | 0.95 to 0.98 | slower | 0.70 |
| Postgres | response 1 MB | 32 | 4.13 | 3.93 to 4.32 | faster | 0.29 |
| Postgres | response 12 MB | 4 | 3.88 | 3.72 to 4.01 | faster | 0.33 |
| Postgres | response 120 KB | 32 | 2.70 | 2.64 to 2.78 | faster | 0.36 |
| Postgres | list 1000 | 32 | 2.56 | 2.46 to 2.60 | faster | 0.40 |
| Postgres | list 1000, gzip | 32 | 1.44 | 1.40 to 1.49 | faster | 0.73 |
| Postgres | json | 1000 | 1.36 | 1.32 to 1.41 | faster | 0.54 |
| Postgres | json | 1 | 1.26 | 1.22 to 1.29 | faster | 0.87 |
| Postgres | json | 256 | 1.22 | 1.17 to 1.25 | faster | 0.75 |
| Postgres | json | 32 | 1.18 | 1.17 to 1.21 | faster | 0.62 |
| Postgres | response 12 KB | 32 | 1.15 | 1.12 to 1.23 | faster | 0.99 |
| Postgres | filtered search | 32 | 0.99 | 0.97 to 1.02 | too close to call | 0.93 |
| Postgres | point lookup 2000/s | 32 | 0.99 | 0.88 to 1.07 | too close to call | 1.01 |
| Postgres | aggregate 100k | 32 | 0.98 | 0.93 to 1.01 | too close to call | 0.83 |
| Postgres | join 100k | 32 | 0.97 | 0.94 to 1.01 | too close to call | 0.89 |
| Postgres | every type | 32 | 0.95 | 0.91 to 0.98 | slower | 1.26 |
| Postgres | every type with NULLs | 32 | 0.91 | 0.89 to 0.96 | slower | 1.24 |
| Postgres | mixed reads | 32 | 0.85 | 0.82 to 0.88 | slower | 1.19 |
| Postgres | point lookup | 256 | 0.84 | 0.82 to 0.88 | slower | 0.65 |
| Postgres | insert | 32 | 0.82 | 0.80 to 0.83 | slower | 1.28 |
| Postgres | list 20 | 32 | 0.80 | 0.78 to 0.82 | slower | 1.38 |
| Postgres | hard text | 32 | 0.79 | 0.78 to 0.81 | slower | 1.50 |
| Postgres | point lookup | 32 | 0.77 | 0.75 to 0.80 | slower | 1.41 |
| Postgres | 50 columns | 32 | 0.76 | 0.73 to 0.77 | slower | 1.47 |
| Postgres | point lookup | 1 | 0.76 | 0.75 to 0.78 | slower | 1.22 |
| Postgres | response 120 B | 32 | 0.74 | 0.71 to 0.76 | slower | 1.45 |
| Postgres | join 20 | 32 | 0.71 | 0.69 to 0.74 | slower | 1.25 |
| Postgres | lookup during a report | 32 | 0.67 | 0.65 to 0.69 | slower | 1.74 |
| SQLite | response 12 MB | 4 | 12.24 | 11.22 to 13.00 | faster | 0.12 |
| SQLite | response 1 MB | 32 | 4.81 | 4.73 to 4.88 | faster | 0.20 |
| SQLite | response 120 KB | 32 | 3.28 | 3.21 to 3.37 | faster | 0.22 |
| SQLite | list 1000 | 32 | 3.16 | 3.12 to 3.23 | faster | 0.24 |
| SQLite | point lookup 2000/s | 32 | 3.15 | 2.82 to 3.50 | faster | 0.32 |
| SQLite | list 1000, gzip | 32 | 1.62 | 1.60 to 1.68 | faster | 0.45 |
| SQLite | point lookup | 1 | 1.25 | 1.22 to 1.27 | faster | 0.72 |
| SQLite | response 12 KB | 32 | 1.25 | 1.22 to 1.28 | faster | 0.40 |
| SQLite | aggregate 100k | 32 | 1.00 | 0.98 to 1.02 | too close to call | 0.65 |
| SQLite | filtered search | 32 | 0.99 | 0.98 to 1.01 | too close to call | 0.67 |
| SQLite | join 100k | 32 | 0.94 | 0.92 to 0.98 | slower | 1.04 |
| SQLite | hard text | 32 | 0.79 | 0.78 to 0.81 | slower | 0.98 |
| SQLite | list 20 | 32 | 0.74 | 0.72 to 0.75 | slower | 0.99 |
| SQLite | lookup during a report | 32 | 0.73 | 0.69 to 0.80 | slower | 0.80 |
| SQLite | mixed reads | 32 | 0.73 | 0.71 to 0.75 | slower | 0.80 |
| SQLite | join 20 | 32 | 0.70 | 0.68 to 0.72 | slower | 1.09 |
| SQLite | point lookup | 256 | 0.63 | 0.61 to 0.65 | slower | 0.93 |
| SQLite | point lookup | 32 | 0.58 | 0.56 to 0.60 | slower | 1.13 |
| SQLite | response 120 B | 32 | 0.58 | 0.56 to 0.59 | slower | 1.12 |
| SQLite | 50 columns | 32 | 0.34 | 0.33 to 0.35 | slower | 2.19 |
| SQLite, writable | update 5 hot rows | 32 | 1.89 | 1.82 to 1.98 | faster | 0.16 |
| SQLite, writable | insert 1000 rows | 32 | 1.31 | 1.27 to 1.36 | faster | 0.51 |
| SQLite, writable | update a row | 32 | 0.75 | 0.72 to 0.77 | slower | 0.88 |
| SQLite, writable | insert a row | 32 | 0.72 | 0.69 to 0.75 | slower | 0.89 |
| SQLite, writable | lookup, nothing writing | 32 | 0.65 | 0.64 to 0.67 | slower | 1.13 |
| SQLite, writable | lookup during 200 writes/s | 32 | 0.64 | 0.60 to 0.67 | slower | 1.18 |
| SQLite, writable | delete a row | 32 | 0.46 | 0.45 to 0.48 | slower | 1.56 |
| MySQL | response 12 MB | 4 | 1.50 | 1.44 to 1.55 | faster | 0.72 |
| MySQL | response 1 MB | 32 | 1.16 | 1.11 to 1.20 | faster | 0.62 |
| MySQL | aggregate 100k | 32 | 1.01 | 0.99 to 1.03 | too close to call | 0.99 |
| MySQL | join 100k | 32 | 1.00 | 0.95 to 1.04 | too close to call | 1.00 |
| MySQL | filtered search | 32 | 0.98 | 0.95 to 1.01 | too close to call | 0.71 |
| MySQL | response 120 KB | 32 | 0.76 | 0.72 to 0.79 | slower | 1.15 |
| MySQL | list 1000 | 32 | 0.70 | 0.67 to 0.71 | slower | 1.25 |
| MySQL | list 1000, gzip | 32 | 0.67 | 0.66 to 0.69 | slower | 1.17 |
| MySQL | point lookup | 1 | 0.63 | 0.62 to 0.65 | slower | 1.81 |
| MySQL | join 20 | 32 | 0.49 | 0.47 to 0.50 | slower | 1.14 |
| MySQL | response 12 KB | 32 | 0.48 | 0.46 to 0.50 | slower | 2.15 |
| MySQL | 50 columns | 32 | 0.41 | 0.40 to 0.42 | slower | 1.76 |
| MySQL | mixed reads | 32 | 0.38 | 0.37 to 0.40 | slower | 2.80 |
| MySQL | list 20 | 32 | 0.34 | 0.32 to 0.35 | slower | 2.09 |
| MySQL | point lookup | 256 | 0.34 | 0.33 to 0.35 | slower | 0.44 |
| MySQL | response 120 B | 32 | 0.33 | 0.32 to 0.34 | slower | 2.40 |
| MySQL | hard text | 32 | 0.31 | 0.30 to 0.32 | slower | 3.39 |
| MySQL | point lookup | 32 | 0.31 | 0.31 to 0.32 | slower | 2.66 |
| MySQL | lookup during a report | 32 | 0.30 | 0.29 to 0.31 | slower | 2.80 |
| MySQL | point lookup 2000/s | 32 | 0.17 | 0.14 to 0.25 | slower | 5.74 |

</details>

## Why earlier numbers looked better

The benchmarks in PRs 72 and 73 gave FastAPI one process, so it could use one core of the four, while quackapi could use all of them. Here
both get the same two cores, and FastAPI gets a process for each.

## Worth doing next

1. Run all tests again with 100 repeats on one build of main that has all of this.
2. Profile `join 20` on Postgres (0.66) and `list 20` on MySQL (0.73), the largest gaps left there.
3. Copy an uploaded file fewer times. A profile of main spends 32% of an upload's CPU time copying it (42% when it is read as text).
4. Repeat on a larger machine with the load generator on a second one. Here the generator limits the fastest test.
