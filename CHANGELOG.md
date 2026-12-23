# Changelog

What changed for people who use quackapi, newest first. Numbers in brackets are pull requests.

## Not released yet

In this repository, but not in version 0.2.0. To use these, [build from source](docs/guide/install.md#from-source).

### Added

- `quackapi_get` calls another service with GET, with the same options and answer columns as `quackapi_post` ([#70]).
- `BODY BLOB` gives a route the exact bytes of the request ([#60]).
- [`quack_to_fastapi`](bridges/to_fastapi/README.md), SQL files that write a route out as FastAPI, Pydantic and
  TypeScript code ([#64]).
- Logging of the SQL that DuckDB runs, with times and errors, and `quackapi_stop(wait := true)` ([#62]). See
  [SQL execution logging](QUERY_LOGGING.md).
- `quackapi_max_nesting_depth` (32 by default) stops a route or statement that calls itself. It used to crash the
  process ([#76]).
- Tokens from Auth0, Okta, Google, Amazon Cognito and similar: `CREATE AUTH … AS JWT` takes a `JWKS` address, RS256 or
  ES256, and checks the issuer and audience ([#96]). See [sign-in](docs/guide/auth.md).
- `CREATE LOGIN` signs browsers in through those providers and starts a session in a cookie ([#96]).
- `quackapi_sign_token` signs a token with a scheme's secret, and `COOKIE` reads one from a cookie ([#96]).
- `REQUIRE`, groups and middleware on event streams and WebSockets ([#96]).
- `trusted_proxies := '127.0.0.1'` on `quackapi_serve` gives rate limits and logs each visitor's address when a proxy is
  in front. The new [HTTPS guide](docs/guide/https.md) has tested Caddy and nginx setups ([#97]).

### Changed

- **`$claims_…` in a stream comes only from the checked credential.** It used to be filled from the query string
  ([#96]).
- **Starting a second server on a port in use is now an error.** Before, both started and shared the requests. To
  run several processes on one port, pass `reuse_port := true` to each ([#78]).
- **Writes that collide on one row are tried again** when that is safe, and answer 409 when it is not. They used to
  answer 500 ([#78]).
- Less work per request: handlers are planned once instead of twice, handlers that read no table skip planning, and
  rows and JSON bodies are converted without extra queries ([#74], [#77], [#81]). Lookups by an indexed column and
  routes that are one `postgres_query` call skip most of DuckDB's planning ([#87]).
- On Linux and macOS, an open connection that sends nothing no longer holds one of the `worker_threads`. A connection
  can now carry 10,000 requests before it is closed, up from 128 ([#87]).
- 10,000 connections can be open at once instead of 256, as far as the process's open-file limit allows ([#104]). See
  [limits](docs/RESOURCE_LIMITS.md).
- `quackapi_serve` sizes the Postgres connection pool to the number of workers and turns off its health check, unless
  you changed those settings ([#87]). See [Postgres](docs/guide/postgres.md).

### Fixed

- A request that waited for a free worker longer than `keep_alive_timeout_sec` was dropped without an answer ([#104]).
- "Try it out" in `/docs` did not work on a page loaded over HTTPS or from another machine: `/openapi.json` named the
  server's own address ([#97]).
- `/openapi.json` was invalid JSON when a parameter had certain defaults, such as a date ([#78]).
- The process could crash on exit after an HTTPS call ([#66]).
- Outbound calls handle relative redirects, 204 answers and the response size limit correctly ([#70]).
- Decimals between -1 and 1 could be written as invalid JSON, such as `.50` ([#87]).
- Closing the database right after interrupting `quackapi_selfdispatch` could crash the process ([#86]).
- Reading models from Gin code gave some fields to the wrong model ([#63]).
- `PARAM x INTEGER DEFAULT -5` works. It was a syntax error ([#101]).
- `''` inside a quoted value means one quote in every statement, such as a route path or a `HEADER` name ([#101]).

### Removed

- `quackapi_apply_middleware`, an internal function that was callable by accident ([#101]).

## 0.2.0 (2026-10-27)

For DuckDB 2.0.0. Several functions were removed or renamed: read [how to upgrade](docs/MIGRATION.md) first.

### Added

- WebSockets, with `CREATE STREAM … WS` ([#57]).
- Endpoints that run the SQL they are sent, and `quackapi_selfdispatch` to do the same without HTTP
  ([#48], [#54], [#59]). See [SQL over HTTP](docs/guide/sql-over-http.md).
- `SCHEDULE` on a route, to run it on a timer as well ([#45]).
- Answers as native Parquet and Arrow, typed answers from `quackapi_post`, and `VARIANT` parameters ([#59]).
- A request log in a table, `quackapi_requests()` for recent requests, trace ids, and logging of chosen headers with
  secrets removed ([#30], [#34], [#35], [#36], [#37], [#38], [#41]).
- A choice between gzip and zstd ([#31]), and a time limit for outbound calls ([#50]).

### Changed

- `quackapi_serve` leaves DuckDB's `memory_limit` and row order setting alone unless you set them ([#55]), and keeps
  DuckDB's own logging on if you had turned it on ([#33]).
- Policies cover more ways to reach a table, and refuse what they cannot check ([#58]).

### Removed

- `quackapi_fetch`, `quackapi_parallel_fetch`, the `pg_dsn` option and the framework-specific import functions
  ([#58]). [How to upgrade](docs/MIGRATION.md) lists what to use instead.

## 0.1.3 (2026-09-23) and 0.1.2 (2026-07-29)

For DuckDB 1.5. 0.1.2 added Windows. These versions have no detailed notes.

## 0.1.1 (2026-07-25)

The first version with [downloadable files](https://github.com/asubbarao/quackapi/releases/tag/v0.1.1), for
DuckDB 1.5.4.

[#30]: https://github.com/asubbarao/quackapi/pull/30
[#31]: https://github.com/asubbarao/quackapi/pull/31
[#33]: https://github.com/asubbarao/quackapi/pull/33
[#34]: https://github.com/asubbarao/quackapi/pull/34
[#35]: https://github.com/asubbarao/quackapi/pull/35
[#36]: https://github.com/asubbarao/quackapi/pull/36
[#37]: https://github.com/asubbarao/quackapi/pull/37
[#38]: https://github.com/asubbarao/quackapi/pull/38
[#41]: https://github.com/asubbarao/quackapi/pull/41
[#45]: https://github.com/asubbarao/quackapi/pull/45
[#48]: https://github.com/asubbarao/quackapi/pull/48
[#50]: https://github.com/asubbarao/quackapi/pull/50
[#54]: https://github.com/asubbarao/quackapi/pull/54
[#55]: https://github.com/asubbarao/quackapi/pull/55
[#57]: https://github.com/asubbarao/quackapi/pull/57
[#58]: https://github.com/asubbarao/quackapi/pull/58
[#59]: https://github.com/asubbarao/quackapi/pull/59
[#60]: https://github.com/asubbarao/quackapi/pull/60
[#62]: https://github.com/asubbarao/quackapi/pull/62
[#63]: https://github.com/asubbarao/quackapi/pull/63
[#64]: https://github.com/asubbarao/quackapi/pull/64
[#66]: https://github.com/asubbarao/quackapi/pull/66
[#70]: https://github.com/asubbarao/quackapi/pull/70
[#74]: https://github.com/asubbarao/quackapi/pull/74
[#76]: https://github.com/asubbarao/quackapi/pull/76
[#77]: https://github.com/asubbarao/quackapi/pull/77
[#78]: https://github.com/asubbarao/quackapi/pull/78
[#81]: https://github.com/asubbarao/quackapi/pull/81
[#86]: https://github.com/asubbarao/quackapi/pull/86
[#87]: https://github.com/asubbarao/quackapi/pull/87
[#96]: https://github.com/asubbarao/quackapi/pull/96
[#101]: https://github.com/asubbarao/quackapi/pull/101
[#104]: https://github.com/asubbarao/quackapi/pull/104
[#97]: https://github.com/asubbarao/quackapi/pull/97
