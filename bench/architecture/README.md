# Architecture benchmark

Compares setups, not features: one Quack API process, a front plus a DuckDB worker over the Quack
protocol, and FastAPI on the same DuckDB file. The findings are in
[docs/research/data-platform-architect.md](../../docs/research/data-platform-architect.md), the raw
numbers in [results/](results/).

Run it on a clean machine from the Actions tab ("Architecture benchmark"), or locally:

```sh
python3 bench/architecture/run.py --duckdb duckdb --quackapi quackapi --quack quack --shellfs shellfs --out results.jsonl
```

It needs Go, Python with FastAPI and uvicorn, and the DuckDB command line. An extension can be a name
or a path to a build. `--only isolation crash` runs a part of it. Without `--quack` or `--shellfs`
those parts are skipped.

| Part | Question |
| --- | --- |
| throughput | How many requests a second, for 1 and 32 clients? |
| isolation | Do small reads stay fast while scans run? Requests arrive on a clock, so waiting is counted |
| memory | Does the process stay near `memory_limit`? |
| idle_connections | How many silent connections block the server? |
| writes | Inserts, and many clients updating one row |
| deploy | Replacing routes under load, broken handlers, changed schemas |
| crash | The worker is killed and comes back |
| compose | One SQL statement that calls APIs, runs shell and Python, creates tables and changes files. `compose/postgres.sql` and `compose/clickhouse.sh` try the same elsewhere |
| shell | Cost and dangers of routes that start commands |

`shell.sql` contains one route that is unsafe on purpose. Do not copy it.
