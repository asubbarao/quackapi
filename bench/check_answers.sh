#!/bin/bash
# Asks quackapi and FastAPI every request of the benchmark once and fails if an answer differs. No load, so it can run anywhere, also in CI.
# Usage: PYTHON_BIN=... PG_DSN=... bench/check_answers.sh DUCKDB QUACKAPI_EXTENSION BENCH_RUNNER
# Needs oha, tera and shellfs for the runner, the postgres and sqlite extensions, and the Python packages in README.md. PG_DSN names an empty database.
set -euo pipefail
export RUNNER_BIN QUACKAPI_BIN LOAD_QUACKAPI LOAD_RUNNER_QUACKAPI
RUNNER_BIN=$(realpath "$1") QUACKAPI_BIN=$RUNNER_BIN LOAD_QUACKAPI="'$(realpath "$2")'" LOAD_RUNNER_QUACKAPI=$LOAD_QUACKAPI
runner=$(realpath "$3")
cd "$(dirname "$0")"
data=$(mktemp -d); trap '"$runner" stop . --results "$data" > /dev/null; rm -rf "$data"' EXIT
export BENCH_DB=$data/bench.duckdb SQLITE_DB=$data/bench.sqlite PARQUET_DIR=$data/parquet PARQUET_DB=$data/parquet.duckdb BIG_DB='' MYSQL_DSN='' PG_DSN PYTHON_BIN
export LOAD_POSTGRES=${LOAD_POSTGRES:-postgres} LOAD_SQLITE=${LOAD_SQLITE:-sqlite} LOAD_MYSQL=${LOAD_MYSQL:-mysql}
duckdb() { "$RUNNER_BIN" -unsigned -batch -no-agent -bail -init /dev/null "$@" > /dev/null; }

duckdb "$BENCH_DB" -f seed.sql -f seed_rich.sql
mkdir "$PARQUET_DIR"
duckdb "$BENCH_DB" -cmd "LOAD $LOAD_SQLITE" -cmd "ATTACH '$SQLITE_DB' AS lite (TYPE sqlite, JOURNAL_MODE 'WAL')" -f seed_sqlite.sql
duckdb "$BENCH_DB" -cmd "LOAD $LOAD_POSTGRES" -cmd "ATTACH '$PG_DSN' AS pg (TYPE postgres)" -f seed_postgres.sql -f seed_rich_postgres.sql
duckdb "$PARQUET_DB" -cmd "LOAD $LOAD_QUACKAPI" -cmd "ATTACH '$BENCH_DB' AS source (READ_ONLY)" -f seed_parquet.sql

"$runner" run . --answers --servers "kind = 'compare' AND backend NOT IN ('mysql', 'duckdb big')" --run-id answers --results "$data" --live off
