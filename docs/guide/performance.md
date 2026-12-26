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

Requests per second on a 2-core server with 32 connections, three interleaved
3-second rounds per setting (the box is noisy, so read the ranges, not single
numbers):

| Route | Default | `tcache_count=65535` | jemalloc |
|---|---|---|---|
| Small JSON, no table | 17,700 to 20,600 | 20,000 to 22,500 | 21,000 to 25,300 |
| Validated POST | 11,100 to 13,200 | 12,200 to 14,800 | 13,600 to 15,600 |
| One row by key (DuckDB file) | 2,450 to 2,460 | 2,630 to 3,040 | 3,070 to 3,230 |
| 20 rows (DuckDB file) | 640 to 790 | 660 to 920 | 740 to 930 |

99th-percentile latency drops with it (one row by key: 17 to 18 ms down to
14 to 17 ms). Resident memory after the load was 87 MB by default and 93 to
96 MB with the setting. Smaller values gave less: 64 and 512 landed between the
default and 65535.

The same setting on a FastAPI + uvicorn server over the same DuckDB file moved
its numbers by 0 to 10%, inside the run-to-run spread. Python serves most of
its small objects from its own allocator, so there is less for glibc's cache to
win. If you benchmark the two against each other, set it for both.

### jemalloc instead

Preloading jemalloc gives the same gain or slightly more:

```sh
LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libjemalloc.so.2 \
  duckdb orders.duckdb -f examples/orders/app.sql
```

Use whichever is easier to deploy. The environment variable needs no extra
package. Adding the three settings below on top of `tcache_count` closed most
of the remaining distance to jemalloc in the same test; on their own they made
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
