# Tests

| Where | What belongs there | Needs |
|---|---|---|
| `sql/` | Everything that `quackapi_request()` can show. It answers a request inside the process, on the same path as a real one | `make release` |
| `python/` | What only a socket, a second process, a browser or another program shows | The header of each file names its command |
| `cpp/` | What only C++ reaches: Ctrl-C, closing a database, and answers compared with DuckDB's byte by byte | The compile commands in the workflow |
| `side_by_side/` | The same shop in FastAPI and in quackapi, asked the same questions ([results](../docs/fastapi-parity.md)) | `uv` |
| `soak/` | Minutes or hours of mixed load: no lost write, no wrong answer, also when the process is killed | `python3` |
| `fuzz/` | Requests that nobody thought to write, and builds with sanitizers ([how](fuzz/README.md)) | clang 18 |

`.github/workflows/MainDistributionPipeline.yml` runs all of them except `fuzz/`, which `Sanitizers.yml` runs, and it is
the place to look up a command. `make test_release` also runs `metrics`, `shutdown` and `serve_threads` of `cpp/`.
What each area guards, and what was deleted and why, is in [GARDENING.md](GARDENING.md).

```bash
make release
make test_release T='"test/sql/quackapi*"'
python3 test/python/test_web_edge.py build/release/duckdb build/release/extension/quackapi/quackapi.duckdb_extension
```

A SQL test whose extension or database is missing is skipped without failing. To run those too, load `httpfs`,
`icu`, `nanoarrow`, `sitting_duck` and `quack` in `DUCKDB_TEST_ON_INIT`, set `QUACKAPI_TEST_PG_DSN` and
`QUACKAPI_TEST_MYSQL_DSN` to databases that may be emptied, and set `QUACKAPI_NETWORK_TESTS=1`.
