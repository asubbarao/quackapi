# Sanitizers and fuzzing

Two builds look for bugs that ordinary tests pass over, and a fuzzer looks for requests nobody thought to write.

| Command | Finds |
|---------|-------|
| `make address_sanitizer` | Builds with AddressSanitizer, UndefinedBehaviorSanitizer and DuckDB's assertions: reads and writes out of bounds, use after free, leaks, overflows |
| `make thread_sanitizer` | Builds with ThreadSanitizer: data races and lock-order inversions |
| `make fuzz FUZZ_SECONDS=60` | Replays `corpus/`, then sends mutated requests to a real server (needs `make address_sanitizer`) |

Both builds need clang 18 with its runtime (`clang-18 libclang-rt-18-dev llvm-18` on Ubuntu). The first build of
either compiles all of DuckDB with checks on and is slow; `ccache` makes later ones quick.

CI runs all of it in `.github/workflows/Sanitizers.yml`: 5 minutes of fuzzing on a pull request, 3 hours every night.

```bash
# SQL tests, and every kind of request at once, under either build
python3 duckdb/scripts/ci/run_tests.py build/address/test/unittest "test/sql/quackapi*"
python3 test/python/test_concurrent_load.py build/thread/duckdb quackapi 60
```

## What the fuzzer does

`quackapi_http_fuzzer.cpp` starts `quackapi_serve()` on a loopback port with the routes in `routes.sql`. One input is
the bytes one client sends, so httplib's parsing, route matching, body parsing, binding and encoding all run as they do
for a real client, and nothing depends on how the code inside is arranged.

A crash or a sanitizer report fails the run. So do these answers:

- none within 8 seconds
- bytes that are not an HTTP response
- a 500: no handler in `routes.sql` can fail, so a 500 means client input got through as a server error
- an `application/json` or `application/problem+json` body that is not JSON, or not UTF-8
- a redirect whose path names another host

## When it fails

The input is saved as `build/fuzz/crash-*` (in CI, the `fuzz-failures` artifact). Replay it with
`build/address/extension/quackapi/quackapi_http_fuzzer FILE`. Fix the cause, add a test to `test/sql/` that fails
without the fix (`quackapi_hostile_input.test` holds the ones so far), and add the input to `corpus/` under a name that
says what it is.

A new way for request bytes to reach a handler needs a route in `routes.sql` and one plain request in `corpus/`. Look at
the request's status: a seed that is refused before it reaches the feature tests nothing.

Parts of an input that mean something to the fuzzer:

| Text | Meaning |
|------|---------|
| `/stream/` | Read the answer until it pauses before saying that there is no more to send. A path that streams needs it |
| `/state/` | Put the tables of these routes back afterwards, so that the input fails again on its own. A route that writes needs it |
| `problem` | Send it to a second server with the same routes, `error_format := 'problem'` and `hide_errors := true` |

`BODY SCHEMA` is left out, because it needs a community extension.
