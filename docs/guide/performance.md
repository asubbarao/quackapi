# Running the server fast

One process setting makes every route faster on Linux, and it costs nothing in
the routes themselves.

## Give the memory allocator a bigger per-thread cache

Start the server with this environment variable, here for the [orders example](../../examples/orders/README.md):

```sh
GLIBC_TUNABLES=glibc.malloc.tcache_count=65535 \
  duckdb orders.duckdb -f examples/orders/app.sql
```

In a systemd unit that is `Environment=GLIBC_TUNABLES=glibc.malloc.tcache_count=65535`,
and in a Dockerfile `ENV GLIBC_TUNABLES=glibc.malloc.tcache_count=65535`.

### Why

DuckDB plans every request's SQL from scratch, and a plan is many
small objects that are allocated, used for a fraction of a millisecond and
freed together. A profile of a one-row lookup spends about 40% of its
instructions in `malloc` and `free`, almost all of it called from DuckDB's
binder, optimizer and executor.

glibc keeps a per-thread cache of freed blocks so that most of those calls
never touch a lock. By default the cache holds 7 blocks of each size. A request
frees far more than 7 blocks of the same size at once, so the rest overflow
into the shared heap, and the next request takes them back from there. Raising
the limit keeps a whole request's worth of blocks in the thread that will reuse
them.

The setting has to be in the environment before the process starts. glibc reads
it once at start-up, and neither an extension nor `mallopt` can change it
later, which is why `quackapi_serve` cannot apply it for you.

### What it gives

Version 0.4.0 in DuckDB 2.0.0, on two cores of a 4-core cloud machine, 32 connections. Each setting
was measured 100 times, beside the others. The table has the median requests per second, and
how many times the default that is, with its 95% range:

| Route | Default | `tcache_count=65535` | jemalloc |
|---|---|---|---|
| Small JSON, no table | 35,700 | 39,900, 1.12x (1.11 to 1.13) | 42,200, 1.19x (1.18 to 1.19) |
| Validated POST | 24,600 | 27,400, 1.11x (1.11 to 1.12) | 28,900, 1.17x (1.17 to 1.19) |
| One row by key (DuckDB file) | 7,810 | 9,700, 1.24x (1.23 to 1.25) | 10,060, 1.29x (1.28 to 1.30) |
| 20 rows (DuckDB file) | 906 | 1,018, 1.12x (1.11 to 1.13) | 1,055, 1.16x (1.15 to 1.17) |

99th-percentile latency drops too on three of the routes (one row by key: 9.0 ms down to 7.9 ms), and stays at
2.1 ms on the small JSON. The server used 118 to 145 MB by default, 132 to 158 MB with the
setting and 121 to 153 MB with jemalloc. In an earlier, shorter test, smaller values gave less: 64 and 512
landed between the default and 65535.

A FastAPI + uvicorn server over the same DuckDB file gains 10 to 12% from the setting on
the two routes that query DuckDB, and nothing to speak of on the other two, where Python serves
most of its small objects from its own allocator. If you benchmark the two against each other, set it for both.
The [benchmark](../../bench/RESULTS.md) sets it for neither.

### jemalloc instead

Preloading jemalloc gives a little more:

```sh
LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libjemalloc.so.2 \
  duckdb orders.duckdb -f examples/orders/app.sql
```

Use whichever is easier to deploy. The environment variable needs no extra
package. Adding the three settings below on top of `tcache_count` closed most
of the remaining distance to jemalloc in an earlier, shorter test; on their own they made
no measurable difference:

```sh
GLIBC_TUNABLES=glibc.malloc.tcache_count=65535:glibc.malloc.mmap_threshold=4294967296:glibc.malloc.trim_threshold=4294967296:glibc.malloc.top_pad=67108864
```

### Memory after large requests

A request or an answer of a megabyte or more leaves freed memory with the thread that served it, so the
next one is faster. While such requests keep coming the server keeps that memory, and hands it back to the
system once a minute. Two seconds after the last one it does so at once: a server that 32 clients had each asked for a 12 MB answer held 1.6 GB,
and went back to 90 MB. Before, it kept 1.1 GB for as long as it ran.

If you set `mmap_threshold` or `trim_threshold` yourself in `GLIBC_TUNABLES`, as in the line above, glibc
keeps what those settings tell it to keep.

### Settings that did not help

- `glibc.malloc.arena_max=2` made the validated POST route slower.
- `glibc.malloc.mxfast=0` was within noise.

### Other platforms

This is glibc on Linux. musl (Alpine) has no such cache, so preload jemalloc or
mimalloc there. macOS and Windows use their own allocators and were not
measured.
