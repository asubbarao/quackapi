# Community extensions considered for the rig

All 491 entries of [duckdb/community-extensions](https://github.com/duckdb/community-extensions) were read on 2026-12-23 for anything
that helps with metrics, tracing, query introspection, system statistics, load generation, charts or live pages. No entry generates HTTP load, so `oha` stays.
"Tried" means built from source and run on DuckDB 2.0.0. "Read" means judged from its documentation or source.

| Extension | Status | Why |
|---|---|---|
| `tera` | used | Renders every statement and page |
| `shellfs` | used | Runs the load generator and reads `ss`, `perf` and `/proc` |
| `quack_flamegraph` | used | Reads profiler stacks as tables (`profile.sql`) |
| `duckfn_kuva` | used | Charts as SVG from one SQL function, about 3 ms each, with no script and nothing loaded from the internet (`live.sql`) |
| `quickjs` | used | Draws the dashboard (`dashboard.sql`) |
| `stats_duck` | tried, a candidate | Has `mann_whitney_u`, `ttest_2samp` and `bootstrap`, which could replace the rig's rule for `too close to call` |
| `duckdb_query_flow` | not on DuckDB 2.0.0 | Shows running queries stage by stage. Its code needs a DuckDB 2.0.1 interface. Try it again after the upgrade, for slow analytical routes: it samples every 100 ms by default, and its own benchmark reports about 1 ms per query |
| `sazgar` | tried, out | CPU and memory per process, but each call waits 200 ms and gives a percentage. `/proc` gives exact counters in about 3 ms. Reconsider for a rig on macOS, which has no `/proc` |
| `system_stats` | tried, out | Memory and network of the whole machine, not of one server |
| `miniplot` | tried, out | Many chart types, but its pages load Plotly from a CDN |
| `quack_metrics` | read, out | Rates and latency for the `quack` protocol, not for HTTP |
| `pyroscope` | read, out | Sends profiles to an outside server |
| `otlp` | read, out | A telemetry receiver that commits about every 5 seconds. The rig already has its rows in tables |
| `lttb` | does not compile on 2.0.0 | Thins long series for charts. Two minutes of samples need no thinning |
| `anofox_visualization` | read, out | SVG charts too, under the BSL licence |
| `cronjob` | read, out | Schedules by the second at best. An interval stream does the same without another extension |
| `cpt` | read, a candidate | Finds the point where a series shifts, for long runs |
| `http_stats`, `observefs` | read, out | Watch DuckDB's own outgoing HTTP and file reads |
| `dash`, `duckdbi`, `sqlnb` | read, out | Interactive tools for a person at the keyboard, not pages the runner can serve by itself |
| `datadog`, `loki`, `prometheus`, `cloudwatch`, `splunk` | read, out | Read from other monitoring systems, and the rig has none |
