#!/bin/bash
# Runs two builds of quackapi side by side and fails if the new one is clearly more than 3% slower on a test. FastAPI takes no part.
# Usage: bench/check_speed.sh DUCKDB OLD_EXTENSION NEW_EXTENSION BENCH_RUNNER
# Exit code 3: slower, 2: no verdict, 1: could not run. REPEATS (20) and TESTS, a condition on the tests in setup.sql, change what runs.
# Both builds have to be made the same way: one made on another machine, or with other flags, can differ in speed for that reason alone.
set -euo pipefail
export RUNNER_BIN QUACKAPI_BIN LOAD_QUACKAPI LOAD_CANDIDATE COMPARE_BUILDS=yes
RUNNER_BIN=$(realpath "$1") QUACKAPI_BIN=$RUNNER_BIN LOAD_QUACKAPI="'$(realpath "$2")'" LOAD_CANDIDATE="'$(realpath "$3")'"
export LOAD_RUNNER_QUACKAPI=$LOAD_QUACKAPI                                 # the old build also runs the benchmark
runner=$(realpath "$4")
cd "$(dirname "$0")"
data=$(mktemp -d); trap '"$runner" stop . --results "$data" > /dev/null; rm -rf "$data"' EXIT
export BENCH_DB=$data/bench.duckdb SQLITE_DB='' PARQUET_DIR='' PARQUET_DB='' BIG_DB='' MYSQL_DSN='' PG_DSN='' PYTHON_BIN=true
"$RUNNER_BIN" -unsigned -batch -no-agent -bail -init /dev/null "$BENCH_DB" -f seed.sql -f seed_rich.sql > /dev/null

# One test for each kind of work that a request can be
tests=${TESTS:-"(test, connections) IN (('json', 32), ('point lookup', 32), ('list 20', 32), ('list 1000', 32), ('validated post', 32), ('body 100 KB', 32), ('aggregate 100k', 32))"}
"$runner" run . --tests "$tests" --servers "backend = 'duckdb' AND server IN ('quackapi', 'quackapi candidate')" --max-slower 3 --repeats "${REPEATS:-20}" \
  --seconds 1 --warmup 300ms --run-id speed --results "$data" --live off
