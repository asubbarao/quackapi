# What the tests are for, and what was deleted

Tests get weeded in rounds. A test that proves nothing is deleted, without asking. This file says what a test must do to
stay, and logs what went and why, so that nobody writes it again.

Names are short: `auth` is `test/sql/quackapi_auth.test`.

## What a test must do

- It fails when a plausible mistake is made in `src/`, and no other test would notice that mistake as well.
- It says what is right, exactly: the status *and* the message, the rows, the whole body. Not "not null", "status is 400
  or more", "200 or 422", "at least one row", or an error that one common word matches.
- It asks for behavior: what a client gets, who is refused, what is stored. Not that a statement answered "Route x
  created", that a setting has the value just written into it, or that a function exists.
- It tests Quackapi, not DuckDB, another extension, or the test's own helper.
- It lives in one place. A socket test holds only what needs a socket, a restart, load or another program; the rest is
  SQL, through `quackapi_request()`.
- It runs on every machine if it can. What needs an extension from the network goes last in its file, because a missing
  one skips the rest.
- It waits for a condition and not for a number of seconds.

## What each area guards

| Area | What must stay true | Files |
|---|---|---|
| Row policies, tenants | A caller sees only their rows and unmasked columns, in every clause and under every name of a table, through views, macros and GraphQL. Errors and statistics reveal nothing hidden. A tenant reaches only its own database. | `policy*`, `hidden_write`, `tenant*`, `test_tenants.py` |
| Sign-in | No key, a wrong key and a dropped scheme are refused, each token for its own reason. A refused password takes as long as a right one. Revoked means at once, also for open streams. Secrets appear nowhere. | `auth*`, `jwt_provider`, `sign_in`, `login`, `passwords`, `api_keys`, `oauth_server`, `test_identity_provider.py`, `test_browser_login.py`, `test_oauth_server.py`, `test_mcp_sign_in.py` |
| Hostile input | Nested, huge or malformed requests end in an error, never in a crash, a 500 or a stuck server. | `hostile_input`, `nesting_depth`, `resource_limits`, `test_body_field_collisions.py`, `test_hostile_upstream.py`, `fuzz/` |
| Parameters and types | A value is stored and returned as it was sent, or refused. Limits are exact. An error names the place and lists every mistake, as Pydantic does. | `param*`, `exact_numeric_bounds`, `native_validation`, `error_types`, `text_*`, `variant` |
| Answers | A write whose answer cannot be sent is undone. Every format keeps the byte limit and the deadline. Fast paths answer what DuckDB answers. | `handler_*`, `empty_and_failed_answers`, `returns`, `direct_select`, `row_writer`, `arrow_body`, `test_arrow.py`, `test_stream_rows.py` |
| Table APIs | Filters see only what the caller may see, a hidden row is 404, values never become SQL. | `table_api*` |
| GraphQL, assistants, API description | Nothing is visible until it is registered. Policies and limits hold as over HTTP. The description matches what the server answers. | `graphql*`, `mcp`, `api_docs*`, `openapi_macros`, `check`, `test_graphql_spec.py`, `test_openapi_documents.py` |
| Definitions | A failed or rolled back change leaves nothing behind. Saved definitions come back with every option. A reload changes all or nothing and never opens what the file closes. | `rollback`, `lifecycle`, `saved*`, `reload*`, `group`, `test_reload*.py` |
| Jobs, queues, programs, self-dispatch | One worker at a time has a job, and no job is lost in a crash. No call outlives its request. Programs run without a shell, and only those the operator chose. | `queue*`, `async_routes`, `selfdispatch*`, `lanes`, `run*`, `test_background_jobs.py`, `test_run_programs.py` |
| Logs and recordings | No secret is written, wherever it came in. Replay writes only to a copy. | `access_log`, `record`, `replay` |
| Caches | No answer is served after something it read has changed, or to a caller with other claims. | `response_cache`, `cache_*`, `handler_cache`, `paginate` |
| Calls out, other databases | Every call ends at its limit and not before. Connections are reused and bounded, and carry nothing from one request to the next. | `fetch`, `http_pool`, `outbound_binary_timeout`, `mount`, `*_call`, `test_fetch.py`, `test_mount*.py`, `test_database_*.py` |
| The server itself | Slow, silent and vanished clients hold nobody up. Stopping is clean. Memory goes back. No confirmed write is lost. | `test_reliability.py`, `test_keep_alive.py`, `test_stop_under_load.py`, `test_memory_after_large_answers.py`, `soak/`, `cpp/` |
| FastAPI | Every difference the docs claim is asked of both servers. | `side_by_side/`, `bench/check_answers.sh` |

## How to check a test

Break the code it is about and see it fail. [gardening/breakages.py](gardening/breakages.py) does this in bulk: one
build holds about 16,000 breakages (an `if` turned around, a statement left out, a `true` made `false`), each switched
on by number. Its first lines have the commands.

Before deleting something that looks odd, look up its history (`git log -S'text' -- file`) and the last table here.

One trap hid two broken tests for weeks: DuckDB's test runner reports a file as *skipped* when a statement fails with a
message that contains "HTTP". CI sets `DUCKDB_TEST_CONFIG` to [sql_errors_fail.json](sql_errors_fail.json) against it.

## When the next round is due

When 3,000 lines of code were added in `src/` and `test/` since the last round, not by the calendar. This prints how many
there are, and the number of files; `COMMIT` is where main stood after the last round, the newest entry in the log below:

```sh
gh api "repos/asubbarao/quackapi/compare/COMMIT...main" --jq '[([.files[]|select(.filename|test("^(src|test)/.*[.](cpp|hpp|test|py|sql|sh)$"))|.additions]|add // 0), (.files|length)]'
```

GitHub lists at most 300 files, so 300 means due as well.

## Log

### 2027-01-02, round 1

Files deleted: 69. Lines of tests: about 10,000 fewer. Each deletion was tried against breakages or checked against the named files.

| Test | What happened | Why | What still covers it |
|---|---|---|---|
| `test/ultra/` (11 files) | deleted | CI never ran it. One script wrote PASS without checking anything. | `compression`, `test_web_edge.py`; every breakage it noticed is noticed elsewhere |
| `test/conformance/` (7 files, 93 cases) | deleted | Called a comparison with FastAPI, but compared with fixed answers, and accepted alternatives for some. | The SQL tests noticed all 260 breakages it did; `side_by_side/` asks a real FastAPI |
| `cpp/raw_blob`, `cpp/websocket` | deleted, unique checks moved | Repeated other tests, one with a mode nobody starts. | `raw_blob`, `test_streams.py`, `test_web_edge.py` |
| `test/http/README.md`, 12 unused fixtures | deleted | Nothing read them. | – |
| `arrow`, `arrow_chunks` | deleted | Looked at the first bytes of an Arrow answer, or were skipped. | `arrow_body`, `test_arrow.py` |
| `format` | deleted | Content types and first characters only. | `exec_route`, `answer_values`, `row_writer` |
| `public_surface` | deleted | Checked that functions removed long ago are still gone. | – |
| `native_protocol`, `native_triggers` | deleted | Tested DuckDB and its Quack extension. | `quack_bridge`, `token_rebuild` |
| `pg_prepare_cache` | deleted, one check moved | Tested DuckDB's Postgres extension. | `postgres_call`, `response_cache` |
| `schedule_cronjob` | deleted | Checked that another extension stores a text the test had just written. | `routes` has the `schedule` column |
| `telemetry_record`, `telemetry_redact`, `telemetry_status`, `logging_defaults` | merged into `access_log` | Five files for one log, mostly "not null" and "one row". The check of the `warn` level passed when nothing was logged at all. | `access_log` compares whole rows |
| `queue_planning`, `queue_transaction` | merged into `queue` | Rollback tested DuckDB. The waiting time after a failure was always set to 0. | `queue` tests 3 s and 9 s waits, and 40 workers racing for 30 jobs |
| `selfdispatch_threads`, `selfdispatch_typed_rows` | merged into `selfdispatch` | One subject in three files. | `selfdispatch` |
| `policy_catalog_native` | merged into `policy_writes` | Repeats. | `policy_writes` |
| `jwt_claims`, `jwt_duplicate_claims` | merged into `auth_edge_cases` | A 401 alone passes when the token is refused for another reason. | `auth_edge_cases` names the reason of 7 bad tokens |
| `option_precedence`, `request_id`, `request_contract_regression` | merged into `request` | Five requests for what two show. | `request` |
| `server_null_options` | merged into `option_messages` | Same refusals. | one loop over 21 options |
| `native_param_metadata` | merged into `exact_numeric_bounds` and `param_syntax` | One route per comparison sign. | those two |
| `openapi_contract_regression`, `check_graphql`, `pydantic_contract` | merged into `api_docs`, `check`, `from_x_native` | Same subjects. | those three |
| `memory_limit`, `large_json`, `route_timeout`, `route_payload_limit` | merged into `batteries`, `resource_limits`, `binary_response`, `raw_blob` | Mostly read back a setting they had just written. | those four |
| `http_pool_bounds` | merged into `http_pool` | One of its two checks read a number that was always 0. | `http_pool` |
| `get`, `http_timeout`, `static_precedence`, `serve_block` | merged into `fetch`, `outbound_binary_timeout`, `static`, `live` | Same subjects; two were skipped on most machines. | those four |
| `policy`, `policy_writes`, `policy_regression` | rewritten, 2,104 lines to 713 | 116 near-identical route and status pairs. The list of "every way we know" to reach a table lacked `UNION`, `GROUP BY`, `HAVING`, `PIVOT` and others; they were added. | themselves |
| `bug_state`, `rollback`, `group`, `hooks`, `webhooks`, `ddl_checks` | trimmed | A cache that no longer exists, and the same two checks after every rollback. | themselves |
| `token_rebuild` | 358 lines to 58 | Two copies of someone's setup file. | itself |
| `auth`, `middleware`, `rate_limit`, `sign_in`, `passwords`, `api_keys`, `jwt_provider`, `oauth_server` | trimmed or rewritten | "Auth x created". Middleware that sets headers, and no look at a header. An error matched by "JWKS". | themselves |
| `graphql`, `graphql_messages`, `graphql_query`, `graphql_mutation`, `graphql_access`, `graphql_route_fields`, `mcp`, `api_docs*`, `function_docs`, `problem` | trimmed | The same refusals many times over; bare counts; wording. | themselves, `graphql_statements`, `test_mcp_tools.py` |
| `envelope`, `param_syntax` | corrected | Expected an old message that contained "HTTP", so the runner called them skipped and their last checks never ran. | themselves |
| `param_types`, `routes`, `table_api*`, `direct_select`, `async_routes`, `saved_routes`, `variant` | trimmed | Confirmation texts, repeats, three refusals that any error satisfied, "any status from 400 up". | themselves, `test_background_jobs.py` |
| `statement_messages`, `option_messages` | 487 lines to 190; loops | Usage texts that other files check. | themselves |
| `native_validation`, `native_async`, `requests_ring`, `post_typed_rows`, `parquet_native` | rewritten | Skipped as a whole without the network, though little of them needs it. | themselves |
| `empty_and_failed_answers`, `route_errors`, `lifecycle`, `handler_*`, `answer_values` | trimmed | "The body is longer than 0". | themselves |
| `saved`, `saved_features`, `record`, `replay`, `reload` | corrected | They saved, restored, saved again and compared, so an option that is never written was missing on both sides and passed. | themselves |
| `selfdispatch` | 16 sleeps and a test that a known limit exists deleted | Slept and hoped; accepted 200 or 504. | itself |
| `compression`, `batteries`, `stream` | rewritten | Checked defaults, and never whether an answer is compressed. | themselves |
| `static`, `response_cache`, `resource_limits`, `outbound_binary_timeout`, `*_call`, `fetch`, `uploads`, `large_body`, `exec_route`, `cache_key`, `quack_bridge` | trimmed or tightened | Errors without an expected text; "400 or more"; a MySQL check that was always true. | themselves |
| `test_http_pool_shutdown.py` | rewritten, 5 minutes to 3 s | Called the public httpbin.org in 20 rounds with a 15 s sleep each. | itself |
| `test_error_paths.py`, `test_reliability.py`, `test_upload.py`, `test_cache_files_pages.py`, `test_api_keys.py`, `test_webhooks.py`, `test_mount*.py`, `test_background_jobs.py`, `test_identity_provider.py` and 14 more | trimmed | Checks that SQL tests make without a socket; "200 or 422"; sleeps; a handler that could never run. | the SQL test of the same name |
| `test_from_x_sql_embed.py` | deleted | Compared the importer SQL with a copy of it in a header. The copy is gone. | `from_x_native` runs the SQL |

## Kept although it looks odd

| Test | The bug it guards |
|---|---|
| `hostile_input`: 100,000 brackets and the 4-second limit | Deep JSON ended the process (9153e88, 3e41bd4) |
| `hostile_input`: redirect with two slashes | It sent the browser to another host |
| `nesting_depth`: one loop through a route, view, GraphQL and stream; 40 chains on 4 threads | Each opens its own connection and had to carry the depth (f2bfef5); a stack overflow on macOS (4db0283) |
| `policy_regression`: `list_transform` with a lambda | An internal error that stopped the whole database (35cda5a) |
| `policy_regression`: `LIKE … ESCAPE`, `stats()`, failing casts | They told what a hidden value is (1a32388, 4d48555) |
| `policy_regression`: `EXPLAIN` with `__internal_barrier` | Policies must not slow down queries that reveal nothing (35cda5a) |
| `policy_writes`, `table_api_write`: a masked key answers 404 | Guessing keys would reveal the value |
| `policy_restored`: edits saved definitions by hand | An older build could have saved a policy a request can steer (5493f6b) |
| `rollback`: two connections | Two rollbacks could bring back what the other took away (d02ebf1) |
| `webhooks`, `saved`: signatures with an empty key | A restored scheme has no secret, and anyone could sign with an empty one |
| `webhooks`: one fixed secret | If the derived secret changed, every customer's check would fail |
| `passwords`: NULL gives false, never NULL | `NOT quackapi_verify_password(...)` would let the caller in |
| `sign_in`: the last letter of a token, `=` after it; `resource_limits`: spellings of `BY` | One token spelled several ways would get several rate limits |
| `middleware`: `//admin//feed`; `param_types`: `/files/./private`; `test_mount.py`: ten spellings of `/private` | Ways around a sign-in |
| `graphql_access`: 200 operations over one fragment, 90 uses of a 1 MB variable | Small requests that cost the server a lot (4d48555) |
| `graphql_edges`: columns named `rn`, `c0`, `claims_sub` | Clashes with names in the generated SQL (52cd3b7) |
| `openapi_macros`: 60,000 paths, the `evil()` document | Documents that hang the server or inject SQL (ce360f6) |
| `param_in_struct` | A parameter without a type made the database refuse every statement (294d18b) |
| `table_api_write`: a tag of more than 12 bytes | A read of freed memory that shorter text hides |
| `routes`: 2,100 routes | The list is longer than one DuckDB vector |
| `handler_answers`: each failing write sent twice | The write stayed although its answer could not be sent (4baaae4); the second goes through the cache |
| `lifecycle`: API_KEY, JWT, API_KEY again | Old keys worked again |
| `option_messages`: NULL for every option | A NULL option ended the session (4e44ff7) |
| `selfdispatch_options`: `SET threads` in a loop | It ended the process (67459dc) |
| `selfdispatch`: rounds of 1 s sleeps with 2 and 3 threads | One statement too few ran at once (PR 162) |
| `record`: the `leak-1` to `leak-11` block; `access_log`: `/reset//…` | Places where secrets were written down (4d48555, 35cda5a) |
| `run`: 50 runs of `echo` with 5 MB of input | A program that does not read could end the server on macOS (cf1cfa3) |
| `outbound_binary_timeout`: 300 calls | A call gave up 1 ms early, in 1 of 50 requests |
| `arrow_body`: a broken base64 block | Positions out of range ended the process |
| `test_body_field_collisions.py` | 32,768 names with one hash value froze the server (4d48555) |
| `test_reliability.py`: sleeps 71 s | Counters of dropped routes filled the memory (31bbe7f) |
| `test_memory_after_large_answers.py`: one client goes on | Freed memory was not handed back (5f71e6a) |
| `test_upload.py`: files that look like numbers, fields named `sql` | They were refused or read from the wrong place (4e80752, 8370ba0) |
| `cpp/serve_threads`: 60 starts; `cpp/selfdispatch_interrupt`: 200 closes | Both ended the process (aefc229, 9f674df) |
| `cpp/password_rounds` | Counts hashes, because a timing test fails on a busy machine (2223d2e) |
