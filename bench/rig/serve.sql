-- Serve the results at / and the live page at /live while the runner does something else. Load after dashboard.sql and live.sql.
FROM quackapi_serve(8200, block := false, access_log := false, max_response_bytes := 1073741824);
-- The sampler runs for as long as something reads it: this curl, which ends with the runner.
SELECT content AS live_view FROM read_text($src$setsid --fork curl -sN --retry 3 --retry-connrefused http://127.0.0.1:8200/live/sampler > "$RIG_DIR/live-sampler.log" 2>&1 < /dev/null; echo http://127.0.0.1:8200/live |$src$);
