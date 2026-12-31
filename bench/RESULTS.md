# Results: quackapi against FastAPI, 100 repeats

Run `2026-12-26-full`: 153 comparisons over eight sets of data, 100 repeats each, 30,600 measurements of one second after half
a second of warmup. No request failed, and both sides gave the same answers. quackapi was main at commit `8669937`, loaded into the
official DuckDB 2.0.0. FastAPI was 0.168.4 on uvicorn 0.58.0 with uvloop, with the official DuckDB Python package. The
[README](README.md) says what is the same on both sides and what cannot be.

| Data | quackapi faster | FastAPI faster | Too close to call |
|---|---|---|---|
| DuckDB | 42 | 0 | 1 |
| DuckDB, 10 million rows | 1 | 0 | 0 |
| DuckDB, writable | 7 | 0 | 0 |
| Parquet | 25 | 0 | 0 |
| Postgres | 17 | 4 | 7 |
| SQLite | 19 | 1 | 1 |
| SQLite, writable | 7 | 0 | 0 |
| MySQL | 7 | 9 | 5 |
| All | 125 | 14 | 14 |

"Faster" and "slower" mean that the 95% range of the 100 paired ratios lies on one side of 1, however small the difference. With 153
comparisons, a few that sit close to 1 can land there by chance.

## Corrections of 2026-12-31

An audit recomputed every row from the saved measurements. The tables match, but three things about them were wrong or too strong. A new run of
everything, 100 repeats on one machine, replaces this page when it is done.

- **`response 12 MB` with 4 connections is not a fair figure.** uvicorn does not spread connections over its processes. In 81 of the 100 repeats on
  DuckDB all four landed on one, and FastAPI used one of its two cores. In the other 19 the ratio is 8.48, not 16.90. It is 7.92 instead of 16.00 on
  Parquet, 4.54 instead of 12.70 on SQLite, 3.38 instead of 3.45 on Postgres and 4.38 instead of 4.48 on MySQL. The test now uses one connection.
- **`point lookup 2000/s` asked for more than some servers could answer.** Its 99th percentile then measures how long the queue grew. On DuckDB FastAPI
  answered 1,879 a second, and on Parquet both sides fell short. Requests per second there are 1.06 (1.04 to 1.10) and 1.27 (1.25 to 1.31) times FastAPI,
  not 42.86 and 1.84. The rate is now 1000/s, and 500/s on Parquet.
- **More than three tests depend on the machine.** The next section compares the two machines. 133 of the 153 verdicts are the same on both, and 20 are not.

## The run used two machines

The cloud machine restarted during repeat 55 and came back on another processor. Repeats 1 to 54 ran on a four-core Xeon at 2.1 GHz, and 55 to
100 on a four-core Xeon at 2.8 GHz that was slower in practice: both servers answered about a quarter fewer requests there. The
interrupted repeat was thrown away and run again. Each pair ran on one machine, so the ratios are fair, but some of them depend on the machine:

| | quackapi faster | FastAPI faster | Too close to call |
|---|---|---|---|
| First machine, 54 repeats | 125 | 11 | 17 |
| Second machine, 46 repeats | 118 | 17 | 18 |

- 114 comparisons are faster on both, and 10 are slower on both.
- 20 have a verdict on one machine, or in all 100 repeats, that another part of the run does not repeat, and in 65 the 95% ranges of the two machines do not overlap.
  Eight of the 20 are on Postgres, four on DuckDB, four on SQLite, three on MySQL and one on Parquet.
- Three have opposite verdicts, all small reads on Postgres: `list 20` (1.12, then 0.87), `point lookup` with 32 connections (1.05, then 0.92) and with 256
  (1.13, then 0.87). Call these level at best. See
  [Fixed after this run](#fixed-after-this-run) for why.
- For the rest, the ratio mostly moves by less than a quarter. The largest moves are `event stream` (1.16, then 1.66) and the latency tests at `2000/s`, where
  small times are divided (32, then 65 on DuckDB). The full table has both numbers.

## Where FastAPI is still faster

In 9 of these 14, quackapi reaches at least 0.90 times FastAPI.

| Data | Test | Connections | Times FastAPI | 95% range | p99 latency ratio | First machine | Second machine |
|---|---|---|---|---|---|---|---|
| Postgres | `join 20` | 32 | 0.74 | 0.73 to 0.76 | 1.49 | 0.75 | 0.74 |
| MySQL | `list 20` | 32 | 0.80 | 0.77 to 0.82 | 1.13 | 0.82 | 0.79 |
| MySQL | `response 120 B` | 32 | 0.83 | 0.80 to 0.84 | 0.82 | 0.81 | 0.84 |
| MySQL | `join 20` | 32 | 0.84 | 0.82 to 0.87 | 0.99 | 0.81 | 0.87 |
| Postgres | `lookup during a report` | 32 | 0.88 | 0.83 to 0.92 | 1.41 | 0.95 | 0.76 |
| MySQL | `response 1 KB` | 32 | 0.90 | 0.88 to 0.92 | 0.86 | 0.89 | 0.90 |
| MySQL | `lookup during a report` | 32 | 0.91 | 0.89 to 0.93 | 1.12 | 0.89 | 0.92 |
| MySQL | `point lookup` | 32 | 0.92 | 0.89 to 0.94 | 0.82 | 0.92 | 0.92 |
| SQLite | `join 100k` | 32 | 0.94 | 0.93 to 0.96 | 0.94 | 0.96 | 0.93 |
| MySQL | `hard text` | 32 | 0.95 | 0.92 to 0.97 | 1.03 | 0.94 | 0.97 |
| Postgres | `insert` | 32 | 0.95 | 0.93 to 0.99 | 1.16 | 1.01 | 0.88 |
| MySQL | `mixed reads` | 32 | 0.96 | 0.92 to 0.98 | 1.22 | 0.96 | 0.95 |
| MySQL | `50 columns` | 32 | 0.97 | 0.93 to 1.00 | 0.91 | 1.00 | 0.92 |
| Postgres | `filtered search` | 32 | 0.98 | 0.96 to 0.99 | 0.95 | 0.99 | 0.98 |

- **Small MySQL queries.** DuckDB's `mysql` extension prepares, executes and closes a statement for each request. asyncmy sends one query.
- **`join 20`, `lookup during a report` and `insert` on Postgres.** Better since, see the next section.
- **`filtered search` on Postgres, `join 100k` on SQLite.** Not profiled yet.

## Fixed after this run

Small Postgres reads fell behind on the second machine because of what Postgres had to do. DuckDB's `postgres` extension sends a statement in three round
trips, and Postgres parses it twice and plans it every time. Postgres has one core here. On the second machine it was up to 98% busy with quackapi's
requests, while quackapi left about a quarter of its own two cores idle. asyncpg keeps a prepared statement and sends one message.

quackapi now has Postgres keep the statement on the connections it keeps. Run `2026-12-27-plan-small` has both builds side by side on the second machine,
20 repeats, no failed requests:

| Test | Connections | Times FastAPI before | After | 95% range |
|---|---|---|---|---|
| `point lookup` | 1 | 1.07 | 1.17 | 1.14 to 1.19 |
| `point lookup` | 32 | 0.97 | 1.16 | 1.10 to 1.20 |
| `point lookup` | 256 | 0.84 | 1.17 | 1.11 to 1.27 |
| `lookup during a report` | 32 | 0.74 | 1.09 | 1.06 to 1.18 |
| `list 20` | 32 | 0.90 | 1.08 | 1.00 to 1.17 |
| `join 20` | 32 | 0.77 | 0.86 | 0.81 to 0.90 |
| `insert` | 32 | 0.93 | 1.18 | 1.10 to 1.23 |
| `response 120 B` | 32 | 0.84 | 1.07 | 0.96 to 1.11 |
| `response 1 KB` | 32 | 1.02 | 1.19 | 1.07 to 1.24 |
| `every type` | 32 | 1.23 | 1.37 | 1.30 to 1.49 |
| `50 columns` | 32 | 1.02 | 1.03 | 0.96 to 1.14 |

`aggregate 100k` and `filtered search` stayed level with FastAPI (run `2026-12-27-plan-heavy`). `join 20` is still behind: the extension still makes three
round trips.

## What changed since the run of the day before

Run `2026-12-25-full` measured commit `877c9df` and counted 119 faster, 23 slower and 11 too close to call. Four fixes and one change in the rig
came between. The two changes to uploads were measured again on 2026-12-31, 100 repeats, because the build before had 32 workers and the build after
had 8 in the first measurement. The others had the same number on both sides, 20 repeats. All pairs ran on one machine:

| Test | Change | Times FastAPI before | After | New build against old | 95% range | Run |
|---|---|---|---|---|---|---|
| `upload 1 MB`, DuckDB | `83229a5` | 1.11 | 1.26 | 1.14 | 1.12 to 1.17 | `2026-12-31-check` |
| `body 1 MB`, DuckDB | `83229a5` | 1.41 | 1.44 | 1.04 | 0.97 to 1.10 | `2026-12-31-check` |
| `body 100 KB`, DuckDB | `83229a5` | 1.44 | 1.46 | 1.00 | 0.96 to 1.01 | `2026-12-31-check` |
| `upload 1 MB`, DuckDB | `e731811` | 1.24 | 1.72 | 1.36 | 1.32 to 1.40 | `2026-12-31-content` |
| `body 1 MB`, DuckDB | `e731811` | 1.43 | 1.44 | 1.02 | 0.97 to 1.05 | `2026-12-31-content` |
| `every type`, Postgres | `8a1556a` | 0.91 | 1.34 | | | `2026-12-26-pg-encode` |
| `every type with NULLs`, Postgres | `8a1556a` | 0.87 | 1.33 | | | `2026-12-26-pg-encode` |
| `delete a row`, SQLite | `95358b9` | 0.86 | 1.77 | | | `2026-12-26-sqlite-writes` |
| `insert a row`, SQLite | `95358b9` | 1.38 | 2.78 | | | `2026-12-26-sqlite-writes` |
| `update a row`, SQLite | `95358b9` | 1.40 | 2.76 | | | `2026-12-26-sqlite-writes` |

An earlier version of this table gave `83229a5` credit for `body 1 MB` (1.18 to 1.35). That was the worker count, not the change.
The slowdown that `83229a5` repairs came with `35cda5a`. Run `2026-12-31-setback` puts it at 0.85 (0.84 to 0.87) on `upload 1 MB`, 0.97 (0.95 to 0.98) on
`body 100 KB`, and nothing certain on `body 1 MB`.

- `83229a5`: a check that runs before DuckDB's optimizer copied every value of a request twice more, also without any row policy. It came with `35cda5a`.
- `e731811`: DuckDB copied the whole file for each field of it that a route reads, such as `$file.filename`. `$file.content` is now a parameter of its own.
- `8a1556a`: a route that calls `encode` reset its Postgres connection after each request. It now keeps it, as other routes do.
- `95358b9`: SQLite lets one writer at a time in, and a writer that waits sleeps for longer than the write takes. Writers of one file now queue inside quackapi.

**The engine build.** Until this run, quackapi ran inside a DuckDB that we compiled, and FastAPI used the official Python package. Both are DuckDB 2.0.0 from the
same commit (`d54cbbe3df`), but ours is slower. People load the extension into the official DuckDB, so the rig now does the same. Run `2026-12-31-engine`
has quackapi `3a6a27c` both ways, 100 repeats, 32 connections, the same number of workers on both sides. The official build is 3% to 9%
faster in six DuckDB tests and 5% to 16% in five Parquet tests, and no different in the other four:

<details>
<summary>15 tests on both builds</summary>

| Data | Test | Times FastAPI, our build | Official build | Official build against ours | 95% range |
|---|---|---|---|---|---|
| DuckDB | `50 columns` | 1.06 | 1.13 | 1.07 | 1.06 to 1.08 |
| DuckDB | `filtered search` | 1.11 | 1.19 | 1.07 | 1.07 to 1.08 |
| DuckDB | `join 100k` | 1.11 | 1.15 | 1.04 | 1.03 to 1.05 |
| DuckDB | `json` | 1.03 | 1.12 | 1.09 | 1.08 to 1.10 |
| DuckDB | `list 1000` | 2.19 | 2.24 | 1.03 | 1.02 to 1.04 |
| DuckDB | `list 20` | 1.21 | 1.29 | 1.06 | 1.03 to 1.07 |
| DuckDB | `new connections 1000/s` | 1.00 | 1.00 | 1.00 | 1.00 to 1.00 |
| DuckDB | `point lookup` | 3.26 | 3.24 | 1.01 | 0.99 to 1.02 |
| DuckDB | `upload 1 MB` | 1.52 | 1.51 | 1.00 | 0.99 to 1.02 |
| Parquet | `50 columns` | 0.94 | 1.09 | 1.16 | 1.14 to 1.17 |
| Parquet | `filtered search` | 0.93 | 1.04 | 1.12 | 1.10 to 1.13 |
| Parquet | `join 100k` | 0.95 | 1.03 | 1.09 | 1.08 to 1.10 |
| Parquet | `list 1000` | 2.13 | 2.26 | 1.06 | 1.05 to 1.07 |
| Parquet | `list 20` | 1.11 | 1.15 | 1.05 | 1.03 to 1.06 |
| Parquet | `point lookup` | 1.39 | 1.40 | 1.01 | 0.99 to 1.03 |

</details>

The tables of the older runs are in this file [at `92aaad6`](https://github.com/asubbarao/quackapi/blob/92aaad6/bench/rig/RESULTS.md) and
[at `3321c35`](https://github.com/asubbarao/quackapi/blob/3321c35/bench/rig/RESULTS.md).

Since `f2c2ae6`, quackapi raises its Postgres and MySQL pools to two connections for each handler, so up to 64 here against FastAPI's 32. Two
quackapi servers beside FastAPI need `max_connections` above Postgres's default of 100.

## Memory

The median over all measurements, for all processes of a server.

| Data | quackapi | FastAPI |
|---|---|---|
| DuckDB | 211 MB | 625 MB |
| DuckDB, 10 million rows | 360 MB | 520 MB |
| DuckDB, writable | 179 MB | 231 MB |
| Parquet | 196 MB | 597 MB |
| Postgres | 145 MB | 323 MB |
| SQLite | 136 MB | 500 MB |
| SQLite, writable | 109 MB | 235 MB |
| MySQL | 154 MB | 448 MB |

The largest answers take more while they are sent: up to 669 MB for quackapi, on Postgres.

## Every test

"Times FastAPI" is the median of 100 paired ratios, above 1 when quackapi did better. The range is its 95% range. The
`2000/s` and `1000/s` tests send a fixed number of requests, so they are judged on 99th percentile latency. The p99 column is
quackapi's 99th percentile latency divided by FastAPI's, so below 1 is better. The last two columns are the median on each machine.

The load generator was busy 96% of the time on quackapi's `unknown path`, so it held quackapi back there.

<details>
<summary>All 153 comparisons</summary>

| Data | Test | Connections | Times FastAPI | 95% range | Verdict | p99 latency ratio | First machine | Second machine |
|---|---|---|---|---|---|---|---|---|
| DuckDB | point lookup 2000/s | 32 | 42.86 | 35.51 to 54.23 | faster | 0.02 | 32.04 | 65.45 |
| DuckDB | response 12 MB | 4 | 16.90 | 16.60 to 17.17 | faster | 0.09 | 16.83 | 16.91 |
| DuckDB | static file 100 KB | 32 | 6.87 | 6.77 to 7.16 | faster | 0.12 | 7.08 | 6.81 |
| DuckDB | unknown path | 32 | 5.24 | 5.08 to 5.43 | faster | 0.16 | 5.02 | 5.55 |
| DuckDB | response 1 MB | 32 | 4.39 | 4.33 to 4.51 | faster | 0.21 | 4.29 | 4.51 |
| DuckDB | point lookup | 1 | 4.18 | 4.10 to 4.24 | faster | 0.31 | 4.10 | 4.28 |
| DuckDB | point lookup | 32 | 3.03 | 2.92 to 3.08 | faster | 0.27 | 2.98 | 3.07 |
| DuckDB | point lookup | 256 | 3.02 | 2.95 to 3.05 | faster | 0.25 | 3.02 | 3.01 |
| DuckDB | api key | 32 | 2.60 | 2.43 to 2.73 | faster | 0.31 | 2.82 | 2.18 |
| DuckDB | lookup during a report | 32 | 2.47 | 2.38 to 2.60 | faster | 0.30 | 2.53 | 2.40 |
| DuckDB | list 1000 | 32 | 2.21 | 2.16 to 2.25 | faster | 0.36 | 2.18 | 2.24 |
| DuckDB | rejected post | 32 | 2.04 | 2.00 to 2.13 | faster | 0.32 | 2.21 | 1.97 |
| DuckDB | response 120 KB | 32 | 1.97 | 1.94 to 2.00 | faster | 0.40 | 1.96 | 1.99 |
| DuckDB | list 1000, gzip | 32 | 1.58 | 1.54 to 1.64 | faster | 0.49 | 1.51 | 1.65 |
| DuckDB | nested values | 32 | 1.44 | 1.42 to 1.46 | faster | 0.54 | 1.44 | 1.45 |
| DuckDB | mixed reads | 32 | 1.43 | 1.41 to 1.47 | faster | 0.46 | 1.40 | 1.44 |
| DuckDB | json | 1000 | 1.38 | 1.32 to 1.45 | faster | 0.47 | 1.52 | 1.27 |
| DuckDB | event stream | 2 | 1.37 | 1.24 to 1.53 | faster | 0.93 | 1.16 | 1.66 |
| DuckDB | body 1 MB | 32 | 1.36 | 1.32 to 1.38 | faster | 0.66 | 1.39 | 1.30 |
| DuckDB | hard text | 32 | 1.32 | 1.29 to 1.35 | faster | 0.62 | 1.26 | 1.34 |
| DuckDB | json | 256 | 1.30 | 1.22 to 1.36 | faster | 0.64 | 1.41 | 1.17 |
| DuckDB | json | 1 | 1.27 | 1.23 to 1.32 | faster | 0.84 | 1.36 | 1.19 |
| DuckDB | upload 1 MB | 32 | 1.27 | 1.22 to 1.34 | faster | 0.68 | 1.17 | 1.46 |
| DuckDB | json | 32 | 1.26 | 1.19 to 1.32 | faster | 0.52 | 1.39 | 1.11 |
| DuckDB | plaintext | 32 | 1.26 | 1.15 to 1.31 | faster | 0.53 | 1.41 | 1.08 |
| DuckDB | every type | 32 | 1.25 | 1.21 to 1.26 | faster | 0.61 | 1.21 | 1.27 |
| DuckDB | every type with NULLs | 32 | 1.24 | 1.21 to 1.26 | faster | 0.60 | 1.23 | 1.25 |
| DuckDB | aggregate 100k | 32 | 1.23 | 1.18 to 1.26 | faster | 0.59 | 1.18 | 1.25 |
| DuckDB | response 12 KB | 32 | 1.23 | 1.20 to 1.25 | faster | 0.57 | 1.23 | 1.23 |
| DuckDB | list 20 | 32 | 1.22 | 1.18 to 1.24 | faster | 0.62 | 1.19 | 1.24 |
| DuckDB | aggregate 100k, crowded | 256 | 1.21 | 1.19 to 1.25 | faster | 0.69 | 1.21 | 1.21 |
| DuckDB | response 1 KB | 32 | 1.20 | 1.18 to 1.22 | faster | 0.64 | 1.20 | 1.20 |
| DuckDB | join 20 | 32 | 1.19 | 1.14 to 1.20 | faster | 0.61 | 1.19 | 1.17 |
| DuckDB | vectors | 32 | 1.19 | 1.18 to 1.22 | faster | 0.65 | 1.22 | 1.18 |
| DuckDB | filtered search | 32 | 1.17 | 1.14 to 1.18 | faster | 0.62 | 1.15 | 1.17 |
| DuckDB | response 120 B | 32 | 1.17 | 1.14 to 1.18 | faster | 0.65 | 1.17 | 1.16 |
| DuckDB | json beside 100 idle clients | 32 | 1.14 | 1.11 to 1.20 | faster | 0.87 | 1.13 | 1.20 |
| DuckDB | 50 columns | 32 | 1.13 | 1.10 to 1.14 | faster | 0.63 | 1.17 | 1.09 |
| DuckDB | join 100k | 32 | 1.12 | 1.10 to 1.13 | faster | 0.60 | 1.13 | 1.11 |
| DuckDB | body 100 KB | 32 | 1.09 | 1.02 to 1.16 | faster | 0.60 | 0.97 | 1.19 |
| DuckDB | validated post | 32 | 1.08 | 1.05 to 1.13 | faster | 0.58 | 1.18 | 1.01 |
| DuckDB | body 1 KB | 32 | 1.07 | 1.04 to 1.10 | faster | 0.59 | 1.11 | 1.00 |
| DuckDB | new connections 1000/s | 32 | 1.03 | 0.99 to 1.06 | too close to call | 0.97 | 1.01 | 1.06 |
| DuckDB, 10M rows | lookup in 10 million rows | 32 | 2.51 | 2.43 to 2.57 | faster | 0.38 | 2.49 | 2.53 |
| DuckDB, writable | lookup, nothing writing | 32 | 5.77 | 5.66 to 5.84 | faster | 0.15 | 5.77 | 5.76 |
| DuckDB, writable | lookup during 200 writes/s | 32 | 5.26 | 5.21 to 5.35 | faster | 0.40 | 5.26 | 5.26 |
| DuckDB, writable | insert 1000 rows | 32 | 3.32 | 3.23 to 3.39 | faster | 0.49 | 3.19 | 3.51 |
| DuckDB, writable | update 5 hot rows | 32 | 2.28 | 2.23 to 2.33 | faster | 0.90 | 2.20 | 2.44 |
| DuckDB, writable | insert a row | 32 | 1.76 | 1.71 to 1.87 | faster | 0.92 | 1.66 | 1.99 |
| DuckDB, writable | update a row | 32 | 1.41 | 1.37 to 1.47 | faster | 1.18 | 1.35 | 1.57 |
| DuckDB, writable | delete a row | 32 | 1.37 | 1.33 to 1.46 | faster | 1.09 | 1.28 | 1.53 |
| Parquet | response 12 MB | 4 | 16.00 | 15.53 to 16.21 | faster | 0.10 | 16.19 | 15.62 |
| Parquet | response 1 MB | 32 | 3.29 | 3.25 to 3.37 | faster | 0.30 | 3.26 | 3.34 |
| Parquet | response 120 KB | 32 | 2.22 | 2.18 to 2.28 | faster | 0.36 | 2.17 | 2.33 |
| Parquet | list 1000 | 32 | 2.17 | 2.13 to 2.21 | faster | 0.36 | 2.15 | 2.21 |
| Parquet | point lookup 2000/s | 32 | 1.84 | 1.72 to 2.07 | faster | 0.54 | 1.90 | 1.77 |
| Parquet | point lookup | 1 | 1.64 | 1.58 to 1.68 | faster | 0.65 | 1.56 | 1.79 |
| Parquet | list 1000, gzip | 32 | 1.60 | 1.55 to 1.63 | faster | 0.49 | 1.51 | 1.65 |
| Parquet | response 12 KB | 32 | 1.30 | 1.26 to 1.32 | faster | 0.59 | 1.27 | 1.31 |
| Parquet | point lookup | 32 | 1.28 | 1.25 to 1.33 | faster | 0.62 | 1.22 | 1.38 |
| Parquet | nested values | 32 | 1.27 | 1.25 to 1.30 | faster | 0.60 | 1.26 | 1.29 |
| Parquet | point lookup | 256 | 1.25 | 1.21 to 1.29 | faster | 0.60 | 1.20 | 1.35 |
| Parquet | every type | 32 | 1.21 | 1.19 to 1.24 | faster | 0.62 | 1.20 | 1.22 |
| Parquet | lookup during a report | 32 | 1.21 | 1.19 to 1.26 | faster | 0.60 | 1.18 | 1.24 |
| Parquet | every type with NULLs | 32 | 1.18 | 1.16 to 1.19 | faster | 0.64 | 1.18 | 1.18 |
| Parquet | hard text | 32 | 1.16 | 1.15 to 1.18 | faster | 0.67 | 1.17 | 1.16 |
| Parquet | mixed reads | 32 | 1.16 | 1.14 to 1.18 | faster | 0.57 | 1.15 | 1.16 |
| Parquet | join 20 | 32 | 1.13 | 1.10 to 1.14 | faster | 0.67 | 1.13 | 1.11 |
| Parquet | list 20 | 32 | 1.13 | 1.12 to 1.16 | faster | 0.68 | 1.12 | 1.13 |
| Parquet | response 1 KB | 32 | 1.12 | 1.11 to 1.15 | faster | 0.67 | 1.11 | 1.13 |
| Parquet | vectors | 32 | 1.12 | 1.10 to 1.15 | faster | 0.69 | 1.17 | 1.09 |
| Parquet | aggregate 100k | 32 | 1.11 | 1.09 to 1.12 | faster | 0.67 | 1.11 | 1.10 |
| Parquet | 50 columns | 32 | 1.10 | 1.08 to 1.12 | faster | 0.64 | 1.14 | 1.08 |
| Parquet | response 120 B | 32 | 1.10 | 1.08 to 1.12 | faster | 0.69 | 1.09 | 1.11 |
| Parquet | join 100k | 32 | 1.04 | 1.01 to 1.06 | faster | 0.62 | 1.05 | 1.02 |
| Parquet | filtered search | 32 | 1.03 | 1.02 to 1.05 | faster | 0.63 | 1.07 | 1.01 |
| Postgres | response 1 MB | 32 | 3.86 | 3.75 to 4.00 | faster | 0.31 | 3.82 | 3.96 |
| Postgres | response 12 MB | 4 | 3.45 | 3.33 to 3.58 | faster | 0.35 | 3.55 | 3.28 |
| Postgres | response 120 KB | 32 | 3.12 | 2.96 to 3.25 | faster | 0.39 | 2.84 | 3.36 |
| Postgres | list 1000 | 32 | 2.99 | 2.91 to 3.05 | faster | 0.39 | 2.87 | 3.17 |
| Postgres | response 12 KB | 32 | 1.56 | 1.49 to 1.61 | faster | 0.85 | 1.56 | 1.57 |
| Postgres | list 1000, gzip | 32 | 1.53 | 1.39 to 1.58 | faster | 0.81 | 1.36 | 1.63 |
| Postgres | json | 1000 | 1.39 | 1.36 to 1.43 | faster | 0.45 | 1.48 | 1.29 |
| Postgres | json | 1 | 1.33 | 1.28 to 1.38 | faster | 0.80 | 1.46 | 1.24 |
| Postgres | point lookup 2000/s | 32 | 1.33 | 1.23 to 1.42 | faster | 0.75 | 1.26 | 1.46 |
| Postgres | json | 256 | 1.30 | 1.26 to 1.32 | faster | 0.64 | 1.36 | 1.26 |
| Postgres | every type | 32 | 1.26 | 1.20 to 1.38 | faster | 1.07 | 1.40 | 1.16 |
| Postgres | json | 32 | 1.25 | 1.21 to 1.35 | faster | 0.51 | 1.40 | 1.14 |
| Postgres | every type with NULLs | 32 | 1.22 | 1.17 to 1.32 | faster | 1.03 | 1.39 | 1.13 |
| Postgres | mixed reads | 32 | 1.15 | 1.12 to 1.19 | faster | 0.81 | 1.12 | 1.20 |
| Postgres | point lookup | 1 | 1.10 | 1.07 to 1.12 | faster | 0.95 | 1.10 | 1.10 |
| Postgres | response 1 KB | 32 | 1.09 | 1.05 to 1.11 | faster | 1.07 | 1.10 | 1.06 |
| Postgres | hard text | 32 | 1.08 | 1.04 to 1.11 | faster | 1.22 | 1.12 | 1.00 |
| Postgres | point lookup | 256 | 1.04 | 0.97 to 1.10 | too close to call | 0.56 | 1.13 | 0.87 |
| Postgres | list 20 | 32 | 1.02 | 0.93 to 1.11 | too close to call | 1.15 | 1.12 | 0.87 |
| Postgres | point lookup | 32 | 1.02 | 0.97 to 1.05 | too close to call | 1.21 | 1.05 | 0.92 |
| Postgres | response 120 B | 32 | 1.02 | 1.00 to 1.04 | too close to call | 1.13 | 1.04 | 0.98 |
| Postgres | 50 columns | 32 | 1.01 | 0.99 to 1.03 | too close to call | 1.34 | 1.01 | 1.00 |
| Postgres | aggregate 100k | 32 | 0.99 | 0.98 to 1.00 | too close to call | 0.73 | 1.01 | 0.99 |
| Postgres | filtered search | 32 | 0.98 | 0.96 to 0.99 | slower | 0.95 | 0.99 | 0.98 |
| Postgres | join 100k | 32 | 0.98 | 0.97 to 1.01 | too close to call | 0.86 | 1.01 | 0.97 |
| Postgres | insert | 32 | 0.95 | 0.93 to 0.99 | slower | 1.16 | 1.01 | 0.88 |
| Postgres | lookup during a report | 32 | 0.88 | 0.83 to 0.92 | slower | 1.41 | 0.95 | 0.76 |
| Postgres | join 20 | 32 | 0.74 | 0.73 to 0.76 | slower | 1.49 | 0.75 | 0.74 |
| SQLite | response 12 MB | 4 | 12.70 | 12.47 to 13.07 | faster | 0.11 | 13.80 | 12.31 |
| SQLite | point lookup 2000/s | 32 | 4.97 | 4.12 to 5.49 | faster | 0.20 | 3.58 | 6.05 |
| SQLite | response 1 MB | 32 | 4.83 | 4.76 to 4.92 | faster | 0.19 | 4.82 | 4.86 |
| SQLite | response 120 KB | 32 | 3.59 | 3.47 to 3.69 | faster | 0.22 | 3.43 | 3.76 |
| SQLite | list 1000 | 32 | 3.53 | 3.36 to 3.62 | faster | 0.22 | 3.31 | 3.72 |
| SQLite | point lookup | 1 | 3.04 | 2.87 to 3.21 | faster | 0.42 | 3.49 | 2.62 |
| SQLite | response 12 KB | 32 | 2.39 | 2.35 to 2.45 | faster | 0.24 | 2.32 | 2.51 |
| SQLite | point lookup | 256 | 2.03 | 1.98 to 2.08 | faster | 0.29 | 2.10 | 1.95 |
| SQLite | point lookup | 32 | 1.84 | 1.79 to 1.91 | faster | 0.41 | 2.01 | 1.73 |
| SQLite | list 1000, gzip | 32 | 1.74 | 1.65 to 1.79 | faster | 0.47 | 1.57 | 1.84 |
| SQLite | response 1 KB | 32 | 1.73 | 1.68 to 1.75 | faster | 0.46 | 1.72 | 1.73 |
| SQLite | list 20 | 32 | 1.72 | 1.67 to 1.76 | faster | 0.49 | 1.65 | 1.79 |
| SQLite | mixed reads | 32 | 1.71 | 1.68 to 1.74 | faster | 0.34 | 1.66 | 1.78 |
| SQLite | hard text | 32 | 1.63 | 1.57 to 1.66 | faster | 0.49 | 1.57 | 1.66 |
| SQLite | join 20 | 32 | 1.59 | 1.55 to 1.64 | faster | 0.50 | 1.48 | 1.71 |
| SQLite | response 120 B | 32 | 1.59 | 1.56 to 1.62 | faster | 0.43 | 1.57 | 1.60 |
| SQLite | lookup during a report | 32 | 1.18 | 1.12 to 1.32 | faster | 0.62 | 1.15 | 1.19 |
| SQLite | 50 columns | 32 | 1.06 | 1.04 to 1.10 | faster | 0.80 | 1.02 | 1.12 |
| SQLite | filtered search | 32 | 1.02 | 1.00 to 1.05 | faster | 0.68 | 1.06 | 0.99 |
| SQLite | aggregate 100k | 32 | 0.98 | 0.96 to 1.00 | too close to call | 0.66 | 1.04 | 0.95 |
| SQLite | join 100k | 32 | 0.94 | 0.93 to 0.96 | slower | 0.94 | 0.96 | 0.93 |
| SQLite, writable | update 5 hot rows | 32 | 4.37 | 4.20 to 4.49 | faster | 0.05 | 4.47 | 4.26 |
| SQLite, writable | insert a row | 32 | 2.95 | 2.88 to 3.01 | faster | 0.09 | 2.88 | 3.07 |
| SQLite, writable | update a row | 32 | 2.83 | 2.76 to 2.91 | faster | 0.14 | 2.75 | 2.99 |
| SQLite, writable | lookup during 200 writes/s | 32 | 1.94 | 1.89 to 2.01 | faster | 0.35 | 2.01 | 1.88 |
| SQLite, writable | lookup, nothing writing | 32 | 1.88 | 1.84 to 1.92 | faster | 0.41 | 1.92 | 1.84 |
| SQLite, writable | delete a row | 32 | 1.83 | 1.77 to 1.88 | faster | 0.20 | 1.78 | 1.92 |
| SQLite, writable | insert 1000 rows | 32 | 1.34 | 1.29 to 1.37 | faster | 0.41 | 1.28 | 1.38 |
| MySQL | response 12 MB | 4 | 4.48 | 4.36 to 4.62 | faster | 0.27 | 4.62 | 4.23 |
| MySQL | response 1 MB | 32 | 3.95 | 3.80 to 4.04 | faster | 0.28 | 3.79 | 4.06 |
| MySQL | response 120 KB | 32 | 2.90 | 2.77 to 3.02 | faster | 0.46 | 2.86 | 2.98 |
| MySQL | list 1000 | 32 | 2.42 | 2.38 to 2.50 | faster | 0.58 | 2.50 | 2.39 |
| MySQL | response 12 KB | 32 | 1.42 | 1.39 to 1.46 | faster | 0.67 | 1.42 | 1.43 |
| MySQL | list 1000, gzip | 32 | 1.31 | 1.26 to 1.38 | faster | 0.91 | 1.19 | 1.40 |
| MySQL | point lookup | 1 | 1.13 | 1.07 to 1.19 | faster | 0.97 | 1.23 | 1.04 |
| MySQL | point lookup | 256 | 1.01 | 0.98 to 1.02 | too close to call | 0.13 | 1.01 | 1.02 |
| MySQL | filtered search | 32 | 1.00 | 0.98 to 1.01 | too close to call | 0.65 | 1.01 | 0.99 |
| MySQL | join 100k | 32 | 1.00 | 0.98 to 1.02 | too close to call | 1.00 | 1.00 | 1.00 |
| MySQL | aggregate 100k | 32 | 0.99 | 0.97 to 1.00 | too close to call | 0.99 | 0.98 | 0.99 |
| MySQL | point lookup 2000/s | 32 | 0.98 | 0.94 to 1.01 | too close to call | 1.02 | 0.97 | 0.99 |
| MySQL | 50 columns | 32 | 0.97 | 0.93 to 1.00 | slower | 0.91 | 1.00 | 0.92 |
| MySQL | mixed reads | 32 | 0.96 | 0.92 to 0.98 | slower | 1.22 | 0.96 | 0.95 |
| MySQL | hard text | 32 | 0.95 | 0.92 to 0.97 | slower | 1.03 | 0.94 | 0.97 |
| MySQL | point lookup | 32 | 0.92 | 0.89 to 0.94 | slower | 0.82 | 0.92 | 0.92 |
| MySQL | lookup during a report | 32 | 0.91 | 0.89 to 0.93 | slower | 1.12 | 0.89 | 0.92 |
| MySQL | response 1 KB | 32 | 0.90 | 0.88 to 0.92 | slower | 0.86 | 0.89 | 0.90 |
| MySQL | join 20 | 32 | 0.84 | 0.82 to 0.87 | slower | 0.99 | 0.81 | 0.87 |
| MySQL | response 120 B | 32 | 0.83 | 0.80 to 0.84 | slower | 0.82 | 0.81 | 0.84 |
| MySQL | list 20 | 32 | 0.80 | 0.77 to 0.82 | slower | 1.13 | 0.82 | 0.79 |

</details>

## Why earlier numbers looked better

The benchmarks in PRs 72 and 73 gave FastAPI one process, so it could use one core of the four, while quackapi could use all of them. Here
both get the same two cores, and FastAPI gets a process for each.

## Worth doing next

1. Run everything 100 times with the Postgres fix above, on one machine.
2. Profile `list 20` on MySQL (0.80).
3. Repeat on a larger machine that nobody else uses, with the load generator on a second one. Here the generator limits the fastest test.
