# Results: quackapi against FastAPI, 100 repeats

Run `2026-12-31-blocks`: 154 comparisons over eight sets of data, 100 repeats each, 30,800 measurements of one second (three for `response 12 MB`) after half
a second of warmup. No request failed, and both sides gave the same answers. quackapi was version 0.4.0, commit `3f2b505`, loaded into the
official DuckDB 2.0.0. Version 0.4.1 changes only how outgoing calls wait, which no test uses. FastAPI was 0.168.4 on uvicorn 0.58.0 with uvloop, with the official DuckDB Python package. The
[README](README.md) says what is the same on both sides and what cannot be.

| Data | quackapi faster | FastAPI faster | Too close to call |
|---|---|---|---|
| DuckDB | 43 | 0 | 0 |
| DuckDB, 10 million rows | 2 | 0 | 0 |
| DuckDB, writable | 7 | 0 | 0 |
| Parquet | 25 | 0 | 0 |
| Postgres | 23 | 1 | 4 |
| SQLite | 20 | 1 | 0 |
| SQLite, writable | 7 | 0 | 0 |
| MySQL | 14 | 4 | 3 |
| All | 141 | 6 | 7 |

"Faster" and "slower" mean that the 95% range of the 100 paired ratios lies on one side of 1, however small the difference. With 154
comparisons, a few that sit close to 1 can land there by chance.

## One machine per test, and a second machine as a check

Cloud machines get replaced: the run of 2026-12-26 changed processor halfway, and 20 of its 153 verdicts were different on one of the two. So this run went in
12 blocks of tests, and each block ran from its first repeat to its last on one machine, a four-core Xeon at 2.1 GHz. All 12 had the same one.

Before that, 26 or 27 repeats of every test ran on a four-core Xeon at 2.6 GHz. The verdict there is the same in 137 of 154 tests. In 17 it
differs, and the ratio is then between 0.92 and 1.11 on at least one of the machines. Only two of those have opposite verdicts, both on MySQL: `lookup during a report`
(1.07 here, 0.95 there) and `response 1 KB` (1.07 here, 0.92 there). Call those two level.
The size of a lead depends more on the machine: `json` on DuckDB is 1.87 here and 1.37 there. The last column of [the full table](#every-test) has the ratios of the other machine.

## Where FastAPI is still faster

| Data | Test | Connections | Times FastAPI | 95% range | p99 latency ratio | On the other machine |
|---|---|---|---|---|---|---|
| MySQL | `list 20` | 32 | 0.80 | 0.80 to 0.81 | 1.98 | 0.81 |
| Postgres | `join 20` | 32 | 0.85 | 0.82 to 0.91 | 1.25 | 0.85 |
| MySQL | `join 20` | 32 | 0.86 | 0.85 to 0.87 | 0.98 | 0.86 |
| SQLite | `join 100k` | 32 | 0.96 | 0.95 to 0.97 | 0.98 | 0.94 |
| MySQL | `point lookup 1000/s` | 32 | 0.97 | 0.95 to 0.99 | 1.03 | 1.03 |
| MySQL | `response 120 B` | 32 | 0.98 | 0.98 to 0.99 | 0.70 | 0.84 |

- **MySQL.** DuckDB's `mysql` extension prepares, executes and closes a statement for each request. asyncmy sends one query.
- **`join 20` on Postgres.** The `postgres` extension makes three round trips for each request.
- **`join 100k` on SQLite.** Not profiled yet.

## What was wrong before 2026-12-31

An audit recomputed every row of the older tables from the saved measurements. The sums were right, but some tests were not fair. Do not quote these older figures:

- **`response 12 MB`, 16.90 on DuckDB.** The test had 4 connections, and uvicorn does not spread connections over its processes. In 81 of the 100 repeats all four
  landed on one, so FastAPI used one of its two cores. With one connection each, the lead is 7.79 here.
- **`point lookup 2000/s`, 42.86 on DuckDB and 1.84 on Parquet.** FastAPI could not answer 2,000 requests a second, so the test measured how long its queue grew. The rate is
  now 1000/s, and 500/s on Parquet, which both sides reach.
- **Builds compared with unequal workers.** Some older before-and-after runs gave one build 32 workers and the other 8. They were repeated, see below.

## What single changes did

Each pair of builds ran side by side on one machine, 100 repeats, with the same number of workers. All were measured again on 2026-12-31 or 2027-01-01, because the first measurements had 10 to 20 repeats, and some
gave the builds 32 and 8 workers:

| Test | Change | Times FastAPI before | After | New build against old | 95% range | Run |
|---|---|---|---|---|---|---|
| `upload 1 MB`, DuckDB | `83229a5` | 1.11 | 1.26 | 1.14 | 1.12 to 1.17 | `2026-12-31-check` |
| `body 1 MB`, DuckDB | `83229a5` | 1.41 | 1.44 | 1.04 | 0.97 to 1.10 | `2026-12-31-check` |
| `body 100 KB`, DuckDB | `83229a5` | 1.44 | 1.46 | 1.00 | 0.96 to 1.01 | `2026-12-31-check` |
| `upload 1 MB`, DuckDB | `e731811` | 1.24 | 1.72 | 1.36 | 1.32 to 1.40 | `2026-12-31-content` |
| `body 1 MB`, DuckDB | `e731811` | 1.43 | 1.44 | 1.02 | 0.97 to 1.05 | `2026-12-31-content` |
| `every type`, Postgres | `8a1556a` | 1.04 | 1.67 | 1.61 | 1.57 to 1.62 | `2026-12-31-encode` |
| `every type with NULLs`, Postgres | `8a1556a` | 1.04 | 1.60 | 1.54 | 1.49 to 1.57 | `2026-12-31-encode` |
| `insert a row`, SQLite | `95358b9` | 1.65 | 3.40 | 2.01 | 1.97 to 2.05 | `2026-12-31-writes` |
| `delete a row`, SQLite | `95358b9` | 1.05 | 2.09 | 1.97 | 1.90 to 2.01 | `2026-12-31-writes` |
| `update a row`, SQLite | `95358b9` | 1.65 | 3.23 | 1.94 | 1.90 to 1.98 | `2026-12-31-writes` |
| `update 5 hot rows`, SQLite | `95358b9` | 4.64 | 4.95 | 1.03 | 1.01 to 1.04 | `2026-12-31-writes` |
| `lookup, nothing writing`, SQLite | `95358b9` | 2.42 | 2.41 | 1.00 | 0.98 to 1.01 | `2026-12-31-writes` |
| `insert 1000 rows`, SQLite | `95358b9` | 1.31 | 1.32 | 0.99 | 0.98 to 1.01 | `2026-12-31-writes` |
| `lookup during 200 writes/s`, SQLite | `95358b9` | 2.46 | 2.48 | 0.99 | 0.98 to 1.00 | `2026-12-31-writes` |

An earlier version of this table gave `83229a5` credit for `body 1 MB` (1.18 to 1.35). That was the worker count, not the change.
The slowdown that `83229a5` repairs came with `35cda5a`. Run `2026-12-31-setback` puts it at 0.85 (0.84 to 0.87) on `upload 1 MB`, 0.97 (0.95 to 0.98) on
`body 100 KB`, and nothing certain on `body 1 MB`.

- `83229a5`: a check that runs before DuckDB's optimizer copied every value of a request twice more, also without any row policy. It came with `35cda5a`.
- `e731811`: DuckDB copied the whole file for each field of it that a route reads, such as `$file.filename`. `$file.content` is now a parameter of its own.
- `8a1556a`: a route that calls `encode` reset its Postgres connection after each request. It now keeps it, as other routes do.
- `95358b9`: SQLite lets one writer at a time in, and a writer that waits sleeps for longer than the write takes. Writers of one file now queue inside quackapi.

**Postgres plans (`2026-12-31-plans`).** DuckDB's `postgres` extension sends a statement in three round trips, and Postgres parsed it twice and planned it every time. With `bcb517f`, quackapi has
Postgres keep the statement on the connections it keeps. 100 repeats of `8669937` and `bcb517f` side by side. The last two columns are the time that core 2, which Postgres shares with the benchmark's runner, was busy for each request:

| Test | Connections | Times FastAPI before | After | New build against old | 95% range | Core 2 before, µs | After, µs |
|---|---|---|---|---|---|---|---|
| `insert` | 32 | 1.18 | 1.39 | 1.19 | 1.16 to 1.22 | 113 | 94 |
| `lookup during a report` | 32 | 1.08 | 1.23 | 1.14 | 1.13 to 1.16 | 123 | 107 |
| `join 20` | 32 | 0.73 | 0.83 | 1.14 | 1.12 to 1.16 | 333 | 294 |
| `point lookup` | 1 | 1.17 | 1.27 | 1.11 | 1.08 to 1.13 | 146 | 106 |
| `50 columns` | 32 | 0.99 | 1.03 | 1.04 | 1.01 to 1.06 | 299 | 266 |
| `every type` | 32 | 1.46 | 1.62 | 1.03 | 1.00 to 1.09 | 195 | 160 |
| `point lookup` | 256 | 1.29 | 1.31 | 1.01 | 0.99 to 1.09 | 86 | 65 |
| `list 20` | 32 | 1.31 | 1.29 | 0.99 | 0.97 to 1.04 | 127 | 122 |
| `point lookup` | 32 | 1.29 | 1.32 | 0.99 | 0.97 to 1.02 | 86 | 66 |
| `response 1 KB` | 32 | 1.29 | 1.27 | 0.98 | 0.96 to 1.02 | 106 | 99 |
| `response 120 B` | 32 | 1.17 | 1.15 | 0.97 | 0.95 to 0.99 | 100 | 91 |

The change takes 4% to 27% of the work off that core in every test. That makes quackapi faster only where Postgres is what holds it back. On this machine quackapi's own two cores are full in
most of these tests, so they stay level, and `response 120 B` is 3% slower. An earlier run (`2026-12-27-plan-small`, 20 repeats, a 2.8 GHz machine) had Postgres's core up to 98% busy, and there
`point lookup` with 32 connections went from 0.97 to 1.16 times FastAPI.

**The engine build.** Until 2026-12-26, quackapi ran inside a DuckDB that we compiled, and FastAPI used the official Python package. Both are DuckDB 2.0.0 from the
same commit (`d54cbbe3df`), but ours is slower. People load the extension into the official DuckDB, so the benchmark now does the same. Run `2026-12-31-engine`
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

The tables of older runs are in this file [at `e230e66`](https://github.com/asubbarao/quackapi/blob/e230e66/bench/RESULTS.md),
[at `92aaad6`](https://github.com/asubbarao/quackapi/blob/92aaad6/bench/rig/RESULTS.md) and
[at `3321c35`](https://github.com/asubbarao/quackapi/blob/3321c35/bench/rig/RESULTS.md). The last one before this, `2026-12-26-full`, had 125 faster, 14 slower and 14 too close to call.

Since `f2c2ae6`, quackapi raises its Postgres and MySQL pools to two connections for each handler, so up to 64 here against FastAPI's 32. Two
quackapi servers beside FastAPI need `max_connections` above Postgres's default of 100.

## The first version against 0.4.0

Run `2026-12-31-first` puts commit `7281e02` of 14 December, from before this work, beside version 0.4.0 on DuckDB data: 100 repeats, 8 workers each, both in the official DuckDB 2.0.0.
Version 0.4.0 is faster in all 23 tests, 1.24 to 9.94 times. With 32 workers for the first version (run `2026-12-27-first`, 10 repeats, against main at the time) it was 1.25 to 8.55 times. The machine was restarted after repeat 55, and both parts give the same picture. The first version has no static folders and no upload parameter, so
the upload route here reads the file as text in both builds.

<details>
<summary>23 tests on both versions</summary>

| Test | Connections | Times FastAPI, first version | 0.4.0 | 0.4.0 against the first | 95% range |
|---|---|---|---|---|---|
| `plaintext` | 32 | 0.17 | 1.75 | 9.94 | 9.84 to 10.04 |
| `json` | 256 | 0.18 | 1.77 | 9.92 | 9.73 to 9.98 |
| `json` | 32 | 0.18 | 1.79 | 9.88 | 9.83 to 9.98 |
| `api key` | 32 | 0.35 | 3.40 | 9.65 | 9.60 to 9.76 |
| `validated post` | 32 | 0.19 | 1.61 | 8.62 | 8.52 to 8.66 |
| `json` | 1 | 0.21 | 1.63 | 7.82 | 7.74 to 7.92 |
| `body 1 KB` | 32 | 0.18 | 1.36 | 7.71 | 7.64 to 7.76 |
| `body 100 KB` | 32 | 0.23 | 1.43 | 6.30 | 6.25 to 6.33 |
| `rejected post` | 32 | 0.40 | 2.45 | 6.06 | 6.01 to 6.14 |
| `body 1 MB` | 32 | 0.29 | 1.76 | 6.05 | 5.98 to 6.12 |
| `upload 1 MB` | 32 | 0.26 | 1.35 | 5.19 | 5.17 to 5.24 |
| `point lookup` | 32 | 0.77 | 3.72 | 4.81 | 4.74 to 4.85 |
| `point lookup` | 256 | 0.77 | 3.69 | 4.78 | 4.74 to 4.81 |
| `point lookup` | 1 | 1.10 | 4.15 | 3.80 | 3.78 to 3.85 |
| `response 1 MB` | 32 | 1.31 | 4.27 | 3.26 | 3.24 to 3.27 |
| `list 1000` | 32 | 1.00 | 2.07 | 2.07 | 2.06 to 2.09 |
| `mixed reads` | 32 | 0.76 | 1.44 | 1.91 | 1.89 to 1.93 |
| `list 1000, gzip` | 32 | 0.89 | 1.44 | 1.63 | 1.62 to 1.64 |
| `hard text` | 32 | 0.81 | 1.29 | 1.58 | 1.58 to 1.60 |
| `aggregate 100k` | 32 | 0.85 | 1.23 | 1.45 | 1.44 to 1.46 |
| `list 20` | 32 | 0.83 | 1.20 | 1.44 | 1.43 to 1.44 |
| `join 20` | 32 | 0.84 | 1.18 | 1.40 | 1.39 to 1.41 |
| `filtered search` | 32 | 0.96 | 1.17 | 1.24 | 1.23 to 1.24 |

</details>

## Memory

The median over all measurements, for all processes of a server.

| Data | quackapi | FastAPI |
|---|---|---|
| DuckDB | 226 MB | 531 MB |
| DuckDB, 10 million rows | 366 MB | 524 MB |
| DuckDB, writable | 188 MB | 235 MB |
| Parquet | 205 MB | 604 MB |
| Postgres | 143 MB | 283 MB |
| SQLite | 137 MB | 425 MB |
| SQLite, writable | 120 MB | 220 MB |
| MySQL | 146 MB | 431 MB |

## Every test

"Times FastAPI" is the median of 100 paired ratios, above 1 when quackapi did better. The range is its 95% range. Tests with a fixed number of
requests, such as `point lookup 1000/s`, are judged on 99th percentile latency, and both servers reached the rate in all of them. The p99 column is
quackapi's 99th percentile latency divided by FastAPI's, so below 1 is better. The last column is the ratio and verdict of the repeats on the other machine.

The load generator was busy 98% of the time on quackapi's `unknown path`, so it held quackapi back there.

<details>
<summary>All 154 comparisons</summary>

| Data | Test | Connections | Times FastAPI | 95% range | Verdict | p99 latency ratio | On the other machine |
|---|---|---|---|---|---|---|---|
| DuckDB | static file 100 KB | 32 | 9.56 | 9.42 to 9.91 | faster | 0.21 | 8.11, faster |
| DuckDB | point lookup 1000/s | 32 | 8.18 | 7.47 to 9.20 | faster | 0.12 | 12.49, faster |
| DuckDB | response 12 MB | 1 | 7.79 | 7.60 to 7.98 | faster | 0.15 | 7.72, faster |
| DuckDB | unknown path | 32 | 5.05 | 4.92 to 5.28 | faster | 0.23 | 6.39, faster |
| DuckDB | point lookup | 1 | 4.51 | 4.44 to 4.61 | faster | 0.27 | 3.48, faster |
| DuckDB | response 1 MB | 32 | 4.26 | 4.06 to 4.42 | faster | 0.22 | 4.41, faster |
| DuckDB | point lookup | 32 | 3.95 | 3.83 to 4.04 | faster | 0.33 | 3.38, faster |
| DuckDB | point lookup | 256 | 3.93 | 3.89 to 4.04 | faster | 0.23 | 3.24, faster |
| DuckDB | api key | 32 | 3.49 | 3.43 to 3.58 | faster | 0.43 | 2.76, faster |
| DuckDB | lookup during a report | 32 | 3.12 | 2.96 to 3.30 | faster | 0.31 | 2.93, faster |
| DuckDB | rejected post | 32 | 2.53 | 2.49 to 2.58 | faster | 0.60 | 2.03, faster |
| DuckDB | list 1000 | 32 | 2.04 | 2.01 to 2.08 | faster | 0.39 | 2.20, faster |
| DuckDB | json | 1000 | 2.02 | 1.97 to 2.06 | faster | 0.40 | 1.59, faster |
| DuckDB | body 1 MB | 32 | 1.95 | 1.89 to 2.01 | faster | 0.56 | 1.47, faster |
| DuckDB | response 120 KB | 32 | 1.91 | 1.87 to 1.97 | faster | 0.40 | 1.95, faster |
| DuckDB | json | 32 | 1.87 | 1.83 to 1.91 | faster | 0.65 | 1.37, faster |
| DuckDB | json | 256 | 1.82 | 1.81 to 1.85 | faster | 0.51 | 1.45, faster |
| DuckDB | plaintext | 32 | 1.79 | 1.75 to 1.84 | faster | 0.66 | 1.33, faster |
| DuckDB | validated post | 32 | 1.62 | 1.58 to 1.65 | faster | 0.97 | 1.28, faster |
| DuckDB | json | 1 | 1.58 | 1.55 to 1.62 | faster | 0.68 | 1.23, faster |
| DuckDB | nested values | 32 | 1.49 | 1.45 to 1.51 | faster | 0.53 | 1.54, faster |
| DuckDB | mixed reads | 32 | 1.46 | 1.44 to 1.50 | faster | 0.52 | 1.53, faster |
| DuckDB | list 1000, gzip | 32 | 1.46 | 1.45 to 1.49 | faster | 0.53 | 1.65, faster |
| DuckDB | body 1 KB | 32 | 1.41 | 1.39 to 1.45 | faster | 1.07 | 1.04, too close to call |
| DuckDB | body 100 KB | 32 | 1.39 | 1.37 to 1.44 | faster | 0.93 | 1.30, faster |
| DuckDB | every type | 32 | 1.33 | 1.30 to 1.35 | faster | 0.61 | 1.30, faster |
| DuckDB | hard text | 32 | 1.31 | 1.29 to 1.33 | faster | 0.64 | 1.41, faster |
| DuckDB | event stream | 2 | 1.30 | 1.24 to 1.39 | faster | 0.88 | 1.76, faster |
| DuckDB | every type with NULLs | 32 | 1.28 | 1.26 to 1.31 | faster | 0.61 | 1.29, faster |
| DuckDB | json beside 100 idle clients | 32 | 1.27 | 1.23 to 1.30 | faster | 0.78 | 1.52, faster |
| DuckDB | aggregate 100k, crowded | 256 | 1.25 | 1.24 to 1.27 | faster | 0.69 | 1.26, faster |
| DuckDB | aggregate 100k | 32 | 1.24 | 1.21 to 1.28 | faster | 0.61 | 1.26, faster |
| DuckDB | list 20 | 32 | 1.23 | 1.21 to 1.26 | faster | 0.64 | 1.28, faster |
| DuckDB | filtered search | 32 | 1.23 | 1.21 to 1.26 | faster | 0.61 | 1.18, faster |
| DuckDB | vectors | 32 | 1.23 | 1.21 to 1.26 | faster | 0.65 | 1.21, faster |
| DuckDB | join 20 | 32 | 1.22 | 1.21 to 1.25 | faster | 0.58 | 1.19, faster |
| DuckDB | response 12 KB | 32 | 1.21 | 1.18 to 1.25 | faster | 0.59 | 1.24, faster |
| DuckDB | upload 1 MB | 32 | 1.21 | 1.17 to 1.24 | faster | 0.93 | 1.58, faster |
| DuckDB | response 1 KB | 32 | 1.19 | 1.17 to 1.22 | faster | 0.69 | 1.27, faster |
| DuckDB | 50 columns | 32 | 1.18 | 1.16 to 1.21 | faster | 0.61 | 1.14, faster |
| DuckDB | join 100k | 32 | 1.18 | 1.16 to 1.21 | faster | 0.60 | 1.13, faster |
| DuckDB | response 120 B | 32 | 1.16 | 1.15 to 1.19 | faster | 0.71 | 1.28, faster |
| DuckDB | new connections 1000/s | 32 | 1.10 | 1.07 to 1.13 | faster | 0.91 | 1.11, too close to call |
| DuckDB, 10 million rows | skewed lookup in 10 million rows | 32 | 2.73 | 2.66 to 2.80 | faster | 0.51 | 2.92, faster |
| DuckDB, 10 million rows | lookup in 10 million rows | 32 | 2.43 | 2.39 to 2.47 | faster | 0.48 | 2.59, faster |
| DuckDB, writable | lookup, nothing writing | 32 | 7.05 | 6.97 to 7.15 | faster | 0.27 | 6.27, faster |
| DuckDB, writable | lookup during 200 writes/s | 32 | 6.28 | 6.20 to 6.37 | faster | 0.33 | 5.59, faster |
| DuckDB, writable | insert 1000 rows | 32 | 3.59 | 3.55 to 3.63 | faster | 0.47 | 3.77, faster |
| DuckDB, writable | update 5 hot rows | 32 | 2.33 | 2.30 to 2.39 | faster | 0.90 | 2.56, faster |
| DuckDB, writable | insert a row | 32 | 1.76 | 1.73 to 1.78 | faster | 0.95 | 2.12, faster |
| DuckDB, writable | update a row | 32 | 1.45 | 1.44 to 1.46 | faster | 1.16 | 1.69, faster |
| DuckDB, writable | delete a row | 32 | 1.39 | 1.37 to 1.40 | faster | 1.11 | 1.65, faster |
| Parquet | response 12 MB | 1 | 7.25 | 7.18 to 7.32 | faster | 0.14 | 7.47, faster |
| Parquet | response 1 MB | 32 | 3.28 | 3.24 to 3.31 | faster | 0.29 | 3.49, faster |
| Parquet | response 120 KB | 32 | 2.26 | 2.23 to 2.27 | faster | 0.35 | 2.32, faster |
| Parquet | list 1000 | 32 | 2.20 | 2.18 to 2.23 | faster | 0.36 | 2.22, faster |
| Parquet | point lookup 500/s | 32 | 1.57 | 1.52 to 1.64 | faster | 0.64 | 1.92, faster |
| Parquet | point lookup | 1 | 1.51 | 1.50 to 1.53 | faster | 0.66 | 1.59, faster |
| Parquet | list 1000, gzip | 32 | 1.47 | 1.47 to 1.48 | faster | 0.54 | 1.61, faster |
| Parquet | response 12 KB | 32 | 1.34 | 1.33 to 1.35 | faster | 0.58 | 1.36, faster |
| Parquet | nested values | 32 | 1.32 | 1.31 to 1.33 | faster | 0.58 | 1.30, faster |
| Parquet | point lookup | 256 | 1.29 | 1.28 to 1.30 | faster | 0.66 | 1.37, faster |
| Parquet | point lookup | 32 | 1.29 | 1.27 to 1.30 | faster | 0.64 | 1.38, faster |
| Parquet | every type | 32 | 1.26 | 1.25 to 1.27 | faster | 0.60 | 1.21, faster |
| Parquet | every type with NULLs | 32 | 1.25 | 1.24 to 1.25 | faster | 0.61 | 1.22, faster |
| Parquet | mixed reads | 32 | 1.24 | 1.22 to 1.26 | faster | 0.53 | 1.23, faster |
| Parquet | lookup during a report | 32 | 1.22 | 1.20 to 1.40 | faster | 0.56 | 1.39, faster |
| Parquet | response 1 KB | 32 | 1.20 | 1.19 to 1.21 | faster | 0.64 | 1.14, faster |
| Parquet | join 20 | 32 | 1.19 | 1.19 to 1.20 | faster | 0.62 | 1.14, faster |
| Parquet | hard text | 32 | 1.19 | 1.19 to 1.20 | faster | 0.65 | 1.19, faster |
| Parquet | list 20 | 32 | 1.19 | 1.18 to 1.20 | faster | 0.66 | 1.16, faster |
| Parquet | response 120 B | 32 | 1.17 | 1.16 to 1.18 | faster | 0.66 | 1.16, faster |
| Parquet | aggregate 100k | 32 | 1.15 | 1.14 to 1.15 | faster | 0.65 | 1.13, faster |
| Parquet | 50 columns | 32 | 1.14 | 1.14 to 1.15 | faster | 0.60 | 1.12, faster |
| Parquet | vectors | 32 | 1.14 | 1.13 to 1.15 | faster | 0.68 | 1.07, faster |
| Parquet | filtered search | 32 | 1.09 | 1.08 to 1.10 | faster | 0.61 | 1.03, too close to call |
| Parquet | join 100k | 32 | 1.06 | 1.06 to 1.07 | faster | 0.63 | 1.01, too close to call |
| Postgres | response 1 MB | 32 | 3.26 | 3.16 to 3.35 | faster | 0.36 | 3.69, faster |
| Postgres | response 12 MB | 1 | 3.26 | 3.19 to 3.29 | faster | 0.33 | 3.44, faster |
| Postgres | response 120 KB | 32 | 2.61 | 2.45 to 2.72 | faster | 0.47 | 3.36, faster |
| Postgres | list 1000 | 32 | 2.51 | 2.39 to 2.61 | faster | 0.48 | 2.92, faster |
| Postgres | json | 1000 | 2.15 | 2.10 to 2.18 | faster | 0.38 | 1.60, faster |
| Postgres | json | 32 | 1.98 | 1.92 to 2.03 | faster | 0.68 | 1.42, faster |
| Postgres | json | 256 | 1.96 | 1.93 to 2.00 | faster | 0.46 | 1.51, faster |
| Postgres | response 12 KB | 32 | 1.65 | 1.59 to 1.72 | faster | 0.75 | 1.66, faster |
| Postgres | json | 1 | 1.62 | 1.57 to 1.65 | faster | 0.67 | 1.30, faster |
| Postgres | every type | 32 | 1.55 | 1.50 to 1.58 | faster | 0.85 | 1.51, faster |
| Postgres | every type with NULLs | 32 | 1.40 | 1.35 to 1.48 | faster | 0.91 | 1.36, faster |
| Postgres | insert | 32 | 1.36 | 1.32 to 1.38 | faster | 0.88 | 1.19, faster |
| Postgres | mixed reads | 32 | 1.33 | 1.30 to 1.35 | faster | 0.66 | 1.21, faster |
| Postgres | list 1000, gzip | 32 | 1.32 | 1.28 to 1.35 | faster | 0.95 | 1.60, faster |
| Postgres | list 20 | 32 | 1.29 | 1.26 to 1.31 | faster | 0.92 | 1.14, faster |
| Postgres | point lookup | 32 | 1.29 | 1.26 to 1.33 | faster | 0.77 | 1.15, faster |
| Postgres | point lookup | 256 | 1.29 | 1.26 to 1.32 | faster | 0.47 | 1.11, faster |
| Postgres | lookup during a report | 32 | 1.24 | 1.21 to 1.27 | faster | 1.28 | 1.14, faster |
| Postgres | point lookup 1000/s | 32 | 1.24 | 1.18 to 1.29 | faster | 0.81 | 1.27, faster |
| Postgres | response 1 KB | 32 | 1.23 | 1.20 to 1.26 | faster | 0.89 | 1.10, too close to call |
| Postgres | point lookup | 1 | 1.21 | 1.18 to 1.25 | faster | 0.88 | 1.21, faster |
| Postgres | hard text | 32 | 1.19 | 1.15 to 1.21 | faster | 0.94 | 1.14, faster |
| Postgres | response 120 B | 32 | 1.16 | 1.13 to 1.18 | faster | 0.93 | 1.10, faster |
| Postgres | 50 columns | 32 | 1.03 | 1.00 to 1.05 | too close to call | 1.27 | 1.03, too close to call |
| Postgres | aggregate 100k | 32 | 1.01 | 0.99 to 1.02 | too close to call | 0.72 | 0.99, too close to call |
| Postgres | filtered search | 32 | 0.99 | 0.98 to 1.01 | too close to call | 0.93 | 0.97, slower |
| Postgres | join 100k | 32 | 0.98 | 0.96 to 1.03 | too close to call | 0.84 | 0.99, too close to call |
| Postgres | join 20 | 32 | 0.85 | 0.82 to 0.91 | slower | 1.25 | 0.85, slower |
| SQLite | response 1 MB | 32 | 4.62 | 4.53 to 4.68 | faster | 0.19 | 4.70, faster |
| SQLite | response 12 MB | 1 | 4.26 | 4.22 to 4.32 | faster | 0.23 | 4.26, faster |
| SQLite | point lookup | 1 | 3.78 | 3.69 to 3.83 | faster | 0.31 | 2.73, faster |
| SQLite | response 120 KB | 32 | 3.55 | 3.51 to 3.59 | faster | 0.27 | 3.77, faster |
| SQLite | list 1000 | 32 | 3.45 | 3.42 to 3.48 | faster | 0.27 | 3.71, faster |
| SQLite | lookup during a report | 32 | 2.71 | 2.60 to 2.88 | faster | 0.40 | 3.00, faster |
| SQLite | response 12 KB | 32 | 2.61 | 2.60 to 2.64 | faster | 0.41 | 2.67, faster |
| SQLite | point lookup 1000/s | 32 | 2.57 | 2.50 to 2.70 | faster | 0.39 | 3.06, faster |
| SQLite | point lookup | 256 | 2.53 | 2.50 to 2.56 | faster | 0.33 | 2.15, faster |
| SQLite | point lookup | 32 | 2.50 | 2.47 to 2.52 | faster | 0.79 | 1.97, faster |
| SQLite | mixed reads | 32 | 2.14 | 2.12 to 2.15 | faster | 0.72 | 2.09, faster |
| SQLite | response 1 KB | 32 | 2.12 | 2.10 to 2.13 | faster | 0.93 | 1.94, faster |
| SQLite | list 20 | 32 | 2.11 | 2.09 to 2.12 | faster | 0.90 | 1.92, faster |
| SQLite | response 120 B | 32 | 2.10 | 2.06 to 2.11 | faster | 0.97 | 1.74, faster |
| SQLite | hard text | 32 | 1.82 | 1.81 to 1.84 | faster | 0.90 | 1.77, faster |
| SQLite | join 20 | 32 | 1.79 | 1.78 to 1.80 | faster | 0.95 | 1.85, faster |
| SQLite | list 1000, gzip | 32 | 1.53 | 1.52 to 1.55 | faster | 0.56 | 1.78, faster |
| SQLite | filtered search | 32 | 1.11 | 1.10 to 1.12 | faster | 0.62 | 1.04, too close to call |
| SQLite | 50 columns | 32 | 1.06 | 1.06 to 1.07 | faster | 1.10 | 1.19, faster |
| SQLite | aggregate 100k | 32 | 1.02 | 1.01 to 1.03 | faster | 0.65 | 1.02, too close to call |
| SQLite | join 100k | 32 | 0.96 | 0.95 to 0.97 | slower | 0.98 | 0.94, slower |
| SQLite, writable | update 5 hot rows | 32 | 4.60 | 4.12 to 4.83 | faster | 0.06 | 4.16, faster |
| SQLite, writable | insert a row | 32 | 3.23 | 3.13 to 3.30 | faster | 0.09 | 3.57, faster |
| SQLite, writable | update a row | 32 | 3.04 | 2.95 to 3.16 | faster | 0.13 | 3.24, faster |
| SQLite, writable | lookup during 200 writes/s | 32 | 2.60 | 2.57 to 2.63 | faster | 0.51 | 2.09, faster |
| SQLite, writable | lookup, nothing writing | 32 | 2.52 | 2.49 to 2.56 | faster | 0.75 | 2.06, faster |
| SQLite, writable | delete a row | 32 | 1.99 | 1.93 to 2.04 | faster | 0.20 | 2.05, faster |
| SQLite, writable | insert 1000 rows | 32 | 1.30 | 1.27 to 1.34 | faster | 0.45 | 1.35, faster |
| MySQL | response 12 MB | 1 | 4.19 | 4.14 to 4.22 | faster | 0.26 | 4.11, faster |
| MySQL | response 1 MB | 32 | 3.56 | 3.50 to 3.62 | faster | 0.30 | 4.02, faster |
| MySQL | response 120 KB | 32 | 2.85 | 2.82 to 2.88 | faster | 0.45 | 2.91, faster |
| MySQL | list 1000 | 32 | 2.36 | 2.34 to 2.37 | faster | 0.63 | 2.35, faster |
| MySQL | response 12 KB | 32 | 1.61 | 1.60 to 1.62 | faster | 0.70 | 1.47, faster |
| MySQL | point lookup | 1 | 1.26 | 1.22 to 1.31 | faster | 0.93 | 1.02, too close to call |
| MySQL | point lookup | 256 | 1.23 | 1.21 to 1.24 | faster | 0.11 | 0.99, too close to call |
| MySQL | mixed reads | 32 | 1.20 | 1.17 to 1.21 | faster | 0.92 | 1.03, too close to call |
| MySQL | list 1000, gzip | 32 | 1.13 | 1.12 to 1.14 | faster | 1.08 | 1.41, faster |
| MySQL | point lookup | 32 | 1.13 | 1.11 to 1.14 | faster | 0.71 | 0.97, too close to call |
| MySQL | lookup during a report | 32 | 1.07 | 1.06 to 1.09 | faster | 1.23 | 0.95, slower |
| MySQL | response 1 KB | 32 | 1.07 | 1.05 to 1.08 | faster | 0.71 | 0.92, slower |
| MySQL | hard text | 32 | 1.04 | 1.02 to 1.05 | faster | 1.06 | 0.97, too close to call |
| MySQL | 50 columns | 32 | 1.03 | 1.02 to 1.06 | faster | 0.90 | 1.02, too close to call |
| MySQL | join 100k | 32 | 1.00 | 0.99 to 1.02 | too close to call | 1.00 | 1.00, too close to call |
| MySQL | filtered search | 32 | 1.00 | 1.00 to 1.00 | too close to call | 0.61 | 0.99, too close to call |
| MySQL | aggregate 100k | 32 | 0.99 | 0.98 to 1.01 | too close to call | 1.01 | 0.99, too close to call |
| MySQL | response 120 B | 32 | 0.98 | 0.98 to 0.99 | slower | 0.70 | 0.84, slower |
| MySQL | point lookup 1000/s | 32 | 0.97 | 0.95 to 0.99 | slower | 1.03 | 1.03, too close to call |
| MySQL | join 20 | 32 | 0.86 | 0.85 to 0.87 | slower | 0.98 | 0.86, slower |
| MySQL | list 20 | 32 | 0.80 | 0.80 to 0.81 | slower | 1.98 | 0.81, slower |

</details>

## Why earlier numbers looked better

The benchmarks in PRs 72 and 73 gave FastAPI one process, so it could use one core of the four, while quackapi could use all of them. Here
both get the same two cores, and FastAPI gets a process for each.

## Worth doing next

1. Profile `list 20` on MySQL (0.80) and `join 100k` on SQLite (0.96).
2. Repeat on a larger machine that nobody else uses, with the load generator on a second one. Here the generator limits the fastest test.
