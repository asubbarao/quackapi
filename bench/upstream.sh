#!/bin/sh
# Starts upstream.py on the runner's core, where the databases are too. A copy that already runs is kept, unless the file has changed since.
# It keeps running after a run, like the servers. Usage: sh upstream.sh PORT
address=http://127.0.0.1:$1
wanted=$(sha256sum < upstream.py | cut -d' ' -f1)
[ "$(curl -s --max-time 2 "$address/version")" = "$wanted" ] && exit 0
[ -s "$RESULTS_DIR/upstream.pid" ] && pkill -TERM -s "$(cat "$RESULTS_DIR/upstream.pid")" -f "upstream.py $1"
sleep 0.2
setsid --fork sh -c 'echo $$ > "$RESULTS_DIR/upstream.pid"; exec "$@"' sh taskset -c "$RUNNER_CPUS" "$PYTHON_BIN" upstream.py "$1" > "$RESULTS_DIR/upstream.log" 2>&1 < /dev/null
for _ in $(seq 100); do
    [ "$(curl -s --max-time 2 "$address/version")" = "$wanted" ] && exit 0
    sleep 0.05
done
echo "upstream.py did not start on port $1" >&2
exit 1
