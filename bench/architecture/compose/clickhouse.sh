#!/bin/bash
# What a ClickHouse server can put inside one SELECT. Prints one line per step.
set -u
W=$(mktemp -d); cd "$W"
curl -sS https://clickhouse.com/ | sh >/dev/null 2>&1
./clickhouse server >server.log 2>&1 &
S=$!
q() { curl -sS --max-time 20 "http://127.0.0.1:8123/" --data-binary "$1" | tr '\n' ' ' | cut -c1-260; echo; }
for _ in $(seq 60); do curl -s http://127.0.0.1:8123/ping >/dev/null && break; sleep 0.5; done
echo "version: $(q 'SELECT version()')"
mkdir -p user_files user_scripts; echo '1,a' > user_files/x.csv
echo "read a file: $(q "SELECT * FROM file('x.csv', CSV, 'a Int32, b String')")"
echo "read a file outside user_files: $(q "SELECT * FROM file('/etc/hostname', LineAsString)")"
echo "any shell command: $(q "SELECT * FROM executable('chmod 600 user_files/x.csv', TSV, 'x String')")"
echo "DDL inside a SELECT: $(q "WITH x AS (CREATE TABLE t (a Int32) ENGINE = Memory) SELECT * FROM x")"
echo "POST and read the answer in a SELECT: $(q "SELECT * FROM url('http://127.0.0.1:8650/price/1', JSONEachRow, 'path String, price Int32')")"
# With a script the administrator installs that runs whatever it is sent.
printf '#!/bin/bash\nwhile IFS= read -r line; do bash -c "$line"; done\n' > user_scripts/run.sh; chmod +x user_scripts/run.sh
echo "shell through an installed script: $(q "SELECT * FROM executable('run.sh', TSV, 'x String', (SELECT 'chmod 600 $W/user_files/x.csv && stat -c %a $W/user_files/x.csv'))")"
echo "DDL through that script: $(q "SELECT * FROM executable('run.sh', TSV, 'x String', (SELECT 'curl -s http://127.0.0.1:8123/ --data \"CREATE TABLE made (a Int32) ENGINE = Memory\"; echo done'))")"
echo "table now exists: $(q "SELECT count() FROM system.tables WHERE name = 'made'")"
kill $S
