"""Check streams over a socket: $last_id, how a failure ends them, and events that arrive one by one.

Usage: python test/python/test_streams.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())
OPEN, HIDDEN, SLOW = 18971, 18972, 18973
SLOW_SECONDS = 1.5

SETUP = f"""
LOAD '{EXTENSION}';
SET threads = 4;
CREATE TABLE ev (id INTEGER, v VARCHAR);
INSERT INTO ev VALUES (1, 'a'), (2, 'b');
CREATE ROUTE add POST '/add' PARAM id INTEGER AS INSERT INTO ev VALUES ($id, 'new') RETURNING id;
CREATE STREAM sse GET '/sse' WITH (interval = '100ms') AS
  SELECT id, v FROM ev WHERE id > coalesce($last_id::BIGINT, 0) ORDER BY id;
CREATE STREAM ws WS '/ws' WITH (interval = '100ms') AS
  SELECT id, v FROM ev WHERE id > coalesce($last_id::BIGINT, 0) ORDER BY id;
CREATE STREAM ask WS '/ask' AS
  SELECT id, $message AS said FROM ev WHERE id > coalesce($last_id::BIGINT, 0) ORDER BY id LIMIT 1;
CREATE STREAM deny GET '/deny' AS SELECT quackapi_error(404, 'No such channel', {{'X-Why': 'gone'}}) AS x;
CREATE STREAM ws_deny WS '/ws-deny' AS SELECT quackapi_error(404, 'No such channel') AS x;
CREATE STREAM ws_late WS '/ws-late' AS
  SELECT CASE WHEN $message = 'x' THEN quackapi_error(404, 'No such channel') ELSE 1 END AS x;
CREATE TABLE salaries (who VARCHAR);
INSERT INTO salaries VALUES ('secret');
CREATE STREAM broken GET '/broken' AS SELECT who::INTEGER AS n FROM salaries;
CREATE STREAM ws_broken WS '/ws-broken' AS SELECT who::INTEGER AS n FROM salaries;
CREATE STREAM ws_slow WS '/ws-slow' AS
  SELECT count(*) AS n FROM range(1000000) a, range(1000000) b WHERE a.range + b.range = 7;
CREATE ROUTE cancel_slow POST '/cancel-slow' AS
  SELECT coalesce(bool_or(quackapi_cancel_request(request_id)), false) AS ok
  FROM quackapi_active_requests() WHERE route_name = 'ws_slow';
CREATE ROUTE two POST '/two' FORMAT sse AS
  SELECT 'sources' AS step UNION ALL SELECT (quackapi_post('http://127.0.0.1:{SLOW}/', '{{}}')).body;
CREATE ROUTE steps GET '/steps' FORMAT sse AS
  WITH RECURSIVE s AS (
    SELECT 0 AS n, '' AS body
    UNION ALL
    SELECT n + 1, (quackapi_post('http://127.0.0.1:{SLOW}/', '{{}}')).body FROM s WHERE n < 2
  ) SELECT n FROM s;
CREATE TABLE refused (method VARCHAR, path VARCHAR, room VARCHAR, status INTEGER);
CREATE MIDDLEWARE audit AFTER ALL AS
  INSERT INTO refused SELECT $method, $path, $path_json ->> 'room', $status WHERE $status >= 400;
CREATE AUTH staff AS API_KEY;
CREATE STREAM staff_room WS '/rooms/:room' REQUIRE staff AS SELECT 1 AS n;
CREATE ROUTE refusals GET '/refusals' AS SELECT * FROM refused WHERE method = 'WS' ORDER BY path;
"""


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


class Slow(BaseHTTPRequestHandler):
    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        time.sleep(SLOW_SECONDS)
        self.send_response(200)
        self.send_header("Content-Length", "4")
        self.end_headers()
        self.wfile.write(b"done")

    def log_message(self, *_):
        pass


class Socket:
    """The client side of a WebSocket. `status` is the answer to its handshake."""

    def __init__(self, path, port=OPEN):
        self.socket = socket.create_connection(("127.0.0.1", port), timeout=20)
        key = "dGhlIHNhbXBsZSBub25jZQ=="
        self.socket.sendall(
            f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n".encode()
        )
        self.file = self.socket.makefile("rb")
        self.status = int(self.file.readline().split()[1])
        length = 0
        while (line := self.file.readline()) != b"\r\n":
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":")[1])
        self.body = self.file.read(length) if self.status != 101 else b""

    def send(self, text):
        self.socket.sendall(bytes([0x81, 0x80 | len(text)]) + bytes(4) + text.encode())

    def read(self):
        """A row, or the status and reason of the close frame."""
        kind, length = self.file.read(2)
        if length == 126:
            length = int.from_bytes(self.file.read(2), "big")
        data = self.file.read(length)
        if kind & 0x0F == 8:
            return int.from_bytes(data[:2], "big"), data[2:].decode()
        return json.loads(data)

    def is_silent(self, seconds):
        self.socket.settimeout(seconds)
        try:
            return not self.socket.recv(1, socket.MSG_PEEK)
        except TimeoutError:
            return True
        finally:
            self.socket.settimeout(20)


def request(method, path, body=None, headers=None, port=OPEN):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
    connection.request(method, path, body, headers or {})
    return connection.getresponse()


def add(number):
    answer = request("POST", "/add", json.dumps({"id": number}), {"Content-Type": "application/json"})
    check(answer.status == 200, answer.read())


def a_websocket_sends_each_row_once():
    client = Socket("/ws")
    check(client.status == 101, f"$last_id is optional: {client.status} {client.body}")
    check([client.read()["id"], client.read()["id"]] == [1, 2], "the rows that are there")
    check(client.is_silent(0.5), "the rows come only once")
    add(3)
    check(client.read()["id"] == 3, "then only the new row")
    client = Socket("/ws?last_id=2")
    check(client.read()["id"] == 3, "the client says where to go on")
    client = Socket("/ask")
    for expected in (1, 2, 3):
        client.send("next")
        check(client.read() == {"id": expected, "said": "next"}, "each answer goes on after the one before")


def the_newer_last_id_wins():
    answer = request("GET", "/sse?last_id=0", headers={"Last-Event-ID": "2"})
    check(answer.readline() == b"id: 3\n", "Last-Event-ID is newer than the address")


def a_failed_stream_says_why():
    for port, secret in ((OPEN, True), (HIDDEN, False)):
        answer = request("GET", "/deny", port=port)
        body = answer.read()
        check((answer.status, body) == (404, b'{"detail":"No such channel"}'), f"an event stream: {body}")
        check(answer.getheader("X-Why") == "gone", "with the headers of quackapi_error")
        client = Socket("/ws-deny", port)
        check((client.status, client.body) == (404, body), f"a refused upgrade: {client.status} {client.body}")
        client = Socket("/ws-late", port)
        client.send("x")
        check(client.read() == (4404, "No such channel"), "a later refusal closes with its status")
        answer = request("GET", "/broken", port=port)
        body = answer.read()
        check(answer.status == 500 and (b"secret" in body) == secret, f"a broken event stream: {body}")
        client = Socket("/ws-broken", port)
        check(client.status == 500 and (b"secret" in client.body) == secret, f"a broken WebSocket: {client.body}")


def events_arrive_one_by_one():
    for method, path, first in (("POST", "/two", b"sources"), ("GET", "/steps", b'"n":0')):
        started = time.monotonic()
        answer = request(method, path, headers={"Content-Type": "application/json"})
        line = answer.readline()
        waited = time.monotonic() - started
        check(first in line and waited < SLOW_SECONDS * 0.8, f"{path}: {line} came after {waited:.1f} s")
        rest = answer.read()
        check(rest.count(b"data:") >= 1 and time.monotonic() - started >= SLOW_SECONDS, f"{path}: {rest}")


def refused_upgrades_are_recorded():
    check(Socket("/rooms/7").status == 401, "a key is needed")
    check(Socket("/nowhere").status == 404, "no such stream")
    rows = json.loads(request("GET", "/refusals").read())
    expected = [("/nowhere", None, 404), ("/rooms/7", "7", 401), ("/ws-deny", None, 404)]
    seen = [(row["path"], row["room"], row["status"]) for row in rows]
    check([row for row in expected if row not in seen] == [], f"AFTER ALL saw {seen}")


def a_first_query_can_be_cancelled():
    answers = []
    waiting = threading.Thread(target=lambda: answers.append(Socket("/ws-slow").status))
    waiting.start()
    for _ in range(100):
        if json.loads(request("POST", "/cancel-slow").read())[0]["ok"]:
            break
        time.sleep(0.05)
    waiting.join(10)
    check(answers == [503], f"a cancelled first query refuses the upgrade: {answers}")


def main():
    upstream = ThreadingHTTPServer(("127.0.0.1", SLOW), Slow)
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    serve = f"""
FROM quackapi_serve({OPEN}, http_client := 'httplib', access_log := false);
FROM quackapi_serve({HIDDEN}, http_client := 'httplib', access_log := false, hide_errors := true);
"""
    with subprocess.Popen(
        [DUCKDB, "-unsigned"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, text=True
    ) as db:
        try:
            db.stdin.write(SETUP + serve)
            db.stdin.flush()
            for port in (OPEN, HIDDEN):
                for _ in range(300):
                    try:
                        request("GET", "/health", port=port).read()
                        break
                    except ConnectionError:
                        time.sleep(0.1)
            a_websocket_sends_each_row_once()
            the_newer_last_id_wins()
            a_failed_stream_says_why()
            events_arrive_one_by_one()
            refused_upgrades_are_recorded()
            a_first_query_can_be_cancelled()
        finally:
            db.kill()
    print("Streams: ok")


if __name__ == "__main__":
    main()
