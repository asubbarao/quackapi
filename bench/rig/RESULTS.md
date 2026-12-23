# Results: quackapi against FastAPI, 100 repeats

Run `2026-12-23-100x`: 41 load tests, 100 repeats each, 8,200 measurements of one second after half a second of warmup.
quackapi was commit `1407e7a`. FastAPI was 0.168.4 on uvicorn 0.58.0 with uvloop. Everything ran on one four-core cloud
machine (Xeon at 2.1 GHz), so treat the numbers as preliminary. The [README](README.md) says how the rig works, what is the
same on both sides and what cannot be.

| Verdict | Tests |
|---|---|
| quackapi faster | 20 |
| FastAPI faster | 14 |
| Too close to call | 6 |
| Not valid | 1 |

quackapi uses less memory: a median of 165 MB against 395 MB for FastAPI's two processes on DuckDB, and 118 MB against
192 MB on Postgres.

## Every test

"Times FastAPI" is the median of 100 paired ratios, above 1 when quackapi did better. The range is its 95% range. The two
`2000/s` and `1000/s` tests send a fixed number of requests, so they are judged on 99th percentile latency. The last column is
quackapi's 99th percentile latency divided by FastAPI's, so below 1 is better.

| Backend | Test | Connections | Times FastAPI | 95% range | Verdict | p99 latency ratio |
|---|---|---|---|---|---|---|
| DuckDB | point lookup 2000/s | 32 | 74.32 | 69.27 to 85.49 | faster | 0.01 |
| DuckDB | static file 100 KB | 32 | 5.19 | 5.09 to 5.31 | faster | 0.16 |
| DuckDB | point lookup | 1 | 4.50 | 4.43 to 4.60 | faster | 0.30 |
| DuckDB | unknown path | 32 | 4.21 | 4.11 to 4.42 | faster | 0.22 |
| DuckDB | point lookup | 256 | 3.29 | 3.19 to 3.35 | faster | 0.26 |
| DuckDB | point lookup | 32 | 3.28 | 3.16 to 3.37 | faster | 0.24 |
| DuckDB | list 1000 | 32 | 2.18 | 2.12 to 2.21 | faster | 0.38 |
| DuckDB | api key | 32 | 1.89 | 1.78 to 1.97 | faster | 0.42 |
| DuckDB | rejected post | 32 | 1.88 | 1.83 to 1.98 | faster | 0.35 |
| DuckDB | list 1000, gzip | 32 | 1.60 | 1.56 to 1.65 | faster | 0.50 |
| DuckDB | mixed reads | 32 | 1.43 | 1.40 to 1.47 | faster | 0.45 |
| DuckDB | aggregate 100k, crowded | 256 | 1.22 | 1.18 to 1.25 | faster | 0.74 |
| DuckDB | aggregate 100k | 32 | 1.20 | 1.19 to 1.23 | faster | 0.60 |
| DuckDB | json | 1 | 1.17 | 1.13 to 1.20 | faster | 0.98 |
| DuckDB | list 20 | 32 | 1.16 | 1.12 to 1.20 | faster | 0.66 |
| DuckDB | event stream | 2 | 1.16 | 1.14 to 1.20 | faster | 0.95 |
| DuckDB | json beside 100 idle clients | 32 | 1.12 | 1.10 to 1.16 | faster | 0.89 |
| DuckDB | json | 256 | 1.03 | 0.99 to 1.05 | too close to call | 0.87 |
| DuckDB | json | 32 | 0.98 | 0.96 to 1.01 | too close to call | 0.70 |
| DuckDB | new connections 1000/s | 32 | 0.97 | 0.95 to 1.00 | too close to call | 1.03 |
| DuckDB | plaintext | 32 | 0.95 | 0.92 to 0.98 | slower | 0.72 |
| DuckDB | json | 1000 | 0.92 | 0.91 to 0.94 | slower | 0.49 |
| DuckDB | body 1 KB | 32 | 0.85 | 0.82 to 0.89 | slower | 0.81 |
| DuckDB | validated post | 32 | 0.81 | 0.79 to 0.83 | slower | 0.85 |
| DuckDB | upload 1 MB | 32 | 0.75 | 0.73 to 0.78 | slower | 1.12 |
| DuckDB | body 1 MB | 32 | 0.72 | 0.68 to 0.75 | slower | 1.15 |
| DuckDB | body 100 KB | 32 | 0.62 | 0.59 to 0.63 | slower | 1.02 |
| Postgres | list 1000 | 32 | 2.45 | 2.36 to 2.51 | faster | 0.39 |
| Postgres | list 1000, gzip | 32 | 1.36 | 1.33 to 1.41 | faster | 0.85 |
| Postgres | json | 1 | 1.20 | 1.19 to 1.22 | faster | 0.96 |
| Postgres | json | 1000 | 1.03 | 1.01 to 1.06 | not valid | 0.49 |
| Postgres | json | 256 | 1.03 | 1.00 to 1.05 | too close to call | 0.78 |
| Postgres | point lookup 2000/s | 32 | 1.01 | 0.94 to 1.10 | too close to call | 0.99 |
| Postgres | aggregate 100k | 32 | 0.98 | 0.96 to 1.01 | too close to call | 0.87 |
| Postgres | json | 32 | 0.95 | 0.93 to 0.99 | slower | 0.71 |
| Postgres | mixed reads | 32 | 0.87 | 0.84 to 0.88 | slower | 1.20 |
| Postgres | point lookup | 256 | 0.86 | 0.83 to 0.87 | slower | 0.63 |
| Postgres | insert | 32 | 0.81 | 0.80 to 0.84 | slower | 1.28 |
| Postgres | list 20 | 32 | 0.81 | 0.79 to 0.84 | slower | 1.46 |
| Postgres | point lookup | 1 | 0.78 | 0.77 to 0.81 | slower | 1.24 |
| Postgres | point lookup | 32 | 0.78 | 0.75 to 0.81 | slower | 1.49 |

The load generator was busy 96% of the time or more on `json` at 1,000 connections and on `unknown path`, so it may have held quackapi back there.

## Why FastAPI leads where it does

- **Small Postgres queries.** For each query with parameters, DuckDB's `postgres` extension sends a parse, a second parse, a bind with
  its execute, and `DISCARD ALL`. asyncpg keeps its prepared statement and sends one round trip. quackapi leads again once an
  answer is large enough that writing JSON costs more than the round trips.
- **Bodies and uploads.** quackapi copied a body several times and scanned it one byte at a time.
- **1,000 connections.** quackapi allowed its handlers plus 256 open connections and dropped the rest. That is why
  Postgres `json` at 1,000 connections is not valid: 7 of its 100 repeats had dropped requests.

## The newest code, measured beside it

Run `2026-12-23-pr101`: PR 101 at `3072fa2` and the build above, on the same servers in the same repeats. 15 repeats,
10 for slow clients.

| Test | New build against old | New build against FastAPI |
|---|---|---|
| `json`, 1,000 connections, DuckDB | 1.54 | 1.42, no failed requests |
| `json`, 1,000 connections, Postgres | 1.26 | 1.39, no failed requests |
| `json`, 32 connections, DuckDB | 1.20 | 1.26 |
| `static file 100 KB` | 1.29 | 7.41 |
| `body 1 MB` | 1.23 | 0.94, too close to call |
| `body 100 KB` | 1.23 | 0.73 |
| `upload 1 MB` | 1.06 | 0.80 |

DuckDB and Postgres lookups and lists stayed within 3% of the old build. `insert` measured 0.95 of it, but four alternating profiles
found no difference in CPU time per request.

A profile of that build showed a third of the CPU time of `body 1 MB` in the check for deeply nested JSON, which read the
body one byte at a time. PR 113 fixed that. An equivalent patch, measured the same way beside `3072fa2` (run
`2026-12-23-pr101-nesting`, 15 repeats), brought `body 1 MB` to 1.23 times FastAPI and `body 100 KB` to 0.98, too close to
call. `upload 1 MB` stayed at 0.74.

In a load of two minutes with mixed reads, no request failed. Memory grew by 73 MB for quackapi and 110 MB for FastAPI
on DuckDB, and by 1 MB or less for both on Postgres. That test ran once.

## Why earlier numbers looked better

The benchmarks in PRs 72 and 73 gave FastAPI one process, so it could use one core of the four, while quackapi could use all of them. Here
both get the same two cores, and FastAPI gets a process for each.

## Worth doing next

1. Make uploads faster: `upload 1 MB` is the largest gap left on DuckDB.
2. Finish the run of 100 repeats on `3e41bd4`, which adds the richer data, writes, SQLite, MySQL and Parquet.
3. Repeat on a larger machine with the load generator on a second one. Here the generator limits some of the fastest tests.
4. Ask for fewer round trips per query in DuckDB's `postgres` extension.
