"""Check WITH (stream := true): rows arrive while the query runs, in little memory, and failures are visible.

Usage: python test/python/test_stream_rows.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import csv
import http.client
import io
import json
import re
import subprocess
import sys
import time
from pathlib import Path

PORT = 29373
ROWS = 3_000_000
SETUP = """
SET threads = 2;
CREATE ROUTE big GET '/big' FORMAT csv WITH (stream := true) AS
  SELECT i, 'name, ' || i AS name, 'attachment; filename="big.csv"' AS note FROM range($n::BIGINT) t(i);
CREATE ROUTE lines GET '/lines' FORMAT ndjson WITH (stream := true) AS
  SELECT i, 203 AS response_status, {'X-Rows': 'many'} AS response_headers FROM range($n::BIGINT) t(i);
CREATE ROUTE broken GET '/broken' FORMAT csv WITH (stream := true) AS
  SELECT CASE WHEN i = 1000000 THEN error('late') ELSE i::VARCHAR END AS i FROM range(2000000) t(i);
CREATE ROUTE refused GET '/refused' FORMAT csv WITH (stream := true) AS
  SELECT quackapi_error(403, 'Not today') AS x;
CREATE ROUTE nothing GET '/nothing' FORMAT csv EMPTY STATUS 404 WITH (stream := true) AS SELECT 1 AS x WHERE false;
CREATE STREAM any_topic GET '/topic/:id' AS SELECT 'any ' || $id AS v;
CREATE STREAM one_topic GET '/topic/all' AS SELECT 'all' AS v;
CREATE TABLE seen(i BIGINT);
CREATE ROUTE silent GET '/silent' STATUS 204 WITH (stream := true) AS SELECT i FROM range(5000) t(i);
CREATE ROUTE silent_events GET '/silent-events' FORMAT sse AS SELECT 304 AS response_status, 1 AS i;
CREATE ROUTE write POST '/write' STATUS 204 WITH (stream := true) AS INSERT INTO seen FROM range(5000) RETURNING i;
CREATE ROUTE seen GET '/seen' AS SELECT count(*) AS n FROM seen;
CREATE ROUTE elsewhere GET '/elsewhere' STATUS 303 WITH (stream := true) AS SELECT '/lines' AS location;
CREATE ROUTE own_type GET '/own-type' FORMAT csv WITH (stream := true) AS
  SELECT {'Content-Type': 'text/x', 'Cache-Control': 'max-age=5'} AS response_headers, 1 AS a;
CREATE ROUTE cookies GET '/cookies' AS SELECT 'a=1' AS set_cookie, 'b=2' AS set_cookie, 1 AS n;
CREATE ROUTE large GET '/large' WITH (stream := true) AS SELECT repeat('a', 20000000) AS a;
CREATE ROUTE promised GET '/promised' RETURNS (i BIGINT NOT NULL) WITH (stream := true) AS
  SELECT CASE WHEN $n::INTEGER = 1 THEN NULL ELSE 1::BIGINT END AS i;
CREATE ROUTE endless GET '/endless' FORMAT csv WITH (stream := true) AS SELECT i FROM range(100000000000) t(i);
"""


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def get(path):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.request("GET", path)
    return connection.getresponse()


def resident_mib(pid):
    return int(re.search(r"VmRSS:\s+(\d+)", Path(f"/proc/{pid}/status").read_text())[1]) / 1024


def main():
    binary, extension = sys.argv[1:3]
    server = subprocess.Popen(
        [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    try:
        server.stdin.write(f"LOAD '{extension}';\n{SETUP}\nFROM quackapi_serve({PORT}, block := false);\n")
        server.stdin.flush()
        for _ in range(100):
            try:
                get("/health").read()
                break
            except ConnectionError:
                time.sleep(0.1)

        # An answer far above the 16 MiB limit for collected answers.
        before = resident_mib(server.pid) if sys.platform == "linux" else None
        response = get(f"/big?n={ROWS}")
        check(response.status == 200, response.status)
        check(response.getheader("Content-Type") == "text/csv; charset=utf-8", response.getheaders())
        check(response.getheader("Transfer-Encoding") == "chunked", response.getheaders())
        size = 0
        head = tail = b""
        while piece := response.read(1 << 20):
            size += len(piece)
            head = head or piece[:200]
            tail = (tail + piece)[-200:]
        check(size > 100 * 1024 * 1024, f"{size} bytes")
        first = list(csv.reader(io.StringIO(head.decode())))[:2]
        check(first == [["i", "name", "note"], ["0", "name, 0", 'attachment; filename="big.csv"']], first)
        check(tail.decode().splitlines()[-1].startswith(f"{ROWS - 1},"), tail)
        if before:
            grown = resident_mib(server.pid) - before
            check(grown < 64, f"{size / 2**20:.0f} MiB answer grew the server by {grown:.0f} MiB")

        response = get("/lines?n=3")
        check(response.status == 203 and response.getheader("X-Rows") == "many", response.getheaders())
        check([json.loads(line) for line in response.read().splitlines()] == [{"i": 0}, {"i": 1}, {"i": 2}], "lines")

        # Rows come before the query is done; a client that leaves ends the query.
        started = time.monotonic()
        response = get("/endless")
        check(response.read(100).startswith(b"i\n0\n1\n"), "first rows")
        check(time.monotonic() - started < 5, "first rows are late")
        response.close()

        # Before the first row an error still has a status. After it, the answer breaks off.
        response = get("/refused")
        check((response.status, response.read()) == (403, b'{"detail":"Not today"}'), response.status)
        response = get("/nothing")
        check((response.status, response.read()) == (404, b'{"detail":"Not Found"}'), response.status)
        check(get("/big?n=x").status == 422, "bad parameter")
        try:
            get("/broken").read()
            raise AssertionError("A failed answer looked complete")
        except http.client.IncompleteRead:
            pass

        # The most specific path wins, whichever stream was created first.
        for path, value in (("/topic/all", "all"), ("/topic/7", "any 7")):
            response = get(path)
            line = next(line for line in response if line.startswith(b"data:"))
            check(json.loads(line[5:]) == {"v": value}, line)
            response.close()

        # A status or a handler without a body gets none, and the connection stays usable for the next request.
        connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
        for method, path, status, body in (
            ("GET", "/silent", 204, b""),
            ("GET", "/silent-events", 304, b""),
            ("POST", "/write", 204, b""),
            ("GET", "/seen", 200, b'[{"n":5000}]'),
            ("GET", "/elsewhere", 303, b""),
            ("HEAD", "/large", 200, b""),
            ("GET", "/lines?n=1", 203, b'{"i":0}\n'),
            ("GET", "/promised?n=2", 200, b'[{"i":1}]'),
            ("GET", "/promised?n=1", 500, None),
        ):
            connection.request(method, path)
            response = connection.getresponse()
            sent = response.read()
            check(response.status == status and body in (sent, None), (path, response.status, sent[:100]))
            if not body:
                kind = "application/json" if path in ("/large", "/promised?n=1") else None
                check(response.getheader("Content-Type") == kind, (path, response.getheaders()))
            if path == "/elsewhere":
                check(response.getheader("Location") == "/lines", response.getheaders())

        # The handler's own headers replace the ones a format brings.
        response = get("/own-type")
        check(response.headers.get_all("Content-Type") == ["text/x"], response.getheaders())
        check(response.headers.get_all("Cache-Control") == ["max-age=5"], response.getheaders())

        check(get("/cookies").headers.get_all("Set-Cookie") == ["a=1", "b=2"], "a cookie from each column")

        # A cache must not hand the CSV of one client to another.
        check("Accept" not in get("/big?n=1").getheader("Vary", "").split(", "), "Vary on a route with one format")
        response = get("/large")
        check("Accept" in response.getheader("Vary", "").split(", "), response.getheaders())

        check(get("/lines?n=1").read() == b'{"i":0}\n', "the server still answers")
    finally:
        server.kill()
        server.wait()
    print("Streamed rows: ok")


if __name__ == "__main__":
    main()
