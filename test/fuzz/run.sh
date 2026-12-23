#!/usr/bin/env bash
# Replay the committed corpus, then fuzz for SECONDS in JOBS processes.
# Usage: bash test/fuzz/run.sh [SECONDS] [JOBS]      (after make address_sanitizer)
set -euo pipefail

SECONDS_TO_FUZZ="${1:-60}"
JOBS="${2:-$(nproc)}"
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
FUZZER="$REPO/build/address/extension/quackapi/quackapi_http_fuzzer"
WORK="$REPO/build/fuzz"
# Handler errors are expected here and would bury a report.
SERVER_LOG="$WORK/server.log"

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_stack_use_after_return=1:strict_string_checks=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1}"
export LSAN_OPTIONS="${LSAN_OPTIONS:-suppressions=$REPO/duckdb/.sanitizer-leak-suppressions.txt:print_suppressions=0}"

mkdir -p "$WORK/corpus"
OPTIONS=(-timeout=60 -rss_limit_mb=4096 "-artifact_prefix=$WORK/")

report() {
  echo "The fuzzer failed. Inputs that fail are in $WORK; replay one with:" >&2
  echo "  $FUZZER FILE" >&2
  grep -av '^quackapi' "$SERVER_LOG" | tail -n 150 >&2
  local input
  input="$(ls -S "$WORK"/{crash,leak,timeout,oom}-* 2>/dev/null | tail -n 1 || true)"
  if [[ -n "$input" ]]; then
    echo "The smallest one, to paste into: base64 -d | gunzip > FILE" >&2
    gzip -9c "$input" | base64 -w 0 | head -c 60000 >&2
    echo >&2
  fi
  exit 1
}

echo "Replaying $(ls "$REPO/test/fuzz/corpus" | wc -l) corpus inputs"
"$FUZZER" "${OPTIONS[@]}" "$REPO"/test/fuzz/corpus/* >"$SERVER_LOG" 2>&1 || report

if [[ "$SECONDS_TO_FUZZ" -gt 0 ]]; then
  echo "Fuzzing for $SECONDS_TO_FUZZ s in $JOBS processes"
  "$FUZZER" "${OPTIONS[@]}" "-fork=$JOBS" "-max_total_time=$SECONDS_TO_FUZZ" -max_len=65536 \
    "-dict=$REPO/test/fuzz/http.dict" "$WORK/corpus" "$REPO/test/fuzz/corpus" >"$SERVER_LOG" 2>&1 || report
  grep -a 'cov:' "$SERVER_LOG" | tail -n 1
fi
echo "Fuzzing passed"
