"""Error paths that only a running server reaches: WebSocket sessions, replay verdicts, static files, outbound receipts.

Usage: python test/python/test_error_paths.py DUCKDB_BINARY QUACKAPI_EXTENSION [PORT]
"""

import base64
import http.client
import http.server
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


class Server:
    """A DuckDB shell that serves; sql() runs statements in it and returns what they print."""

    def __init__(self, binary, extension, port, setup, options="", log=None):
        self.port = port
        self.process = subprocess.Popen(
            [binary, "-unsigned", "-init", os.devnull, "-list", "-noheader"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=log or subprocess.DEVNULL,
            text=True,
        )
        self.sql(f"LOAD '{extension}';\n{setup}")
        self.sql(f"FROM quackapi_serve({port}, http_client := 'httplib'{options});")
        deadline = time.monotonic() + 20
        while True:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                return
            except OSError:
                if self.process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("Server did not become ready")
                time.sleep(0.05)

    def sql(self, text):
        self.process.stdin.write(text + "\n.print END_OF_ANSWER\n")
        self.process.stdin.flush()
        lines = []
        while True:
            line = self.process.stdout.readline()
            if not line:
                raise RuntimeError("DuckDB ended")
            if line.strip() == "END_OF_ANSWER":
                return lines
            lines.append(line.rstrip("\n"))

    def request(self, method, path, headers=None):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        connection.request(method, path, headers=headers or {})
        response = connection.getresponse()
        body = response.read()
        connection.close()
        return response.status, dict(response.getheaders()), body

    def close(self):
        self.process.stdin.write("FROM quackapi_stop();\n.quit\n")
        self.process.stdin.close()
        self.process.wait(timeout=20)


def read_exactly(client, size):
    data = b""
    while len(data) < size:
        part = client.recv(size - len(data))
        if not part:
            raise ConnectionError("closed")
        data += part
    return data


def websocket(port, path, messages, answers):
    """Sends (opcode, bytes) messages, or bytes as they are; returns up to `answers` frames, a Close as (code, reason)."""
    with socket.create_connection(("127.0.0.1", port), timeout=15) as client:
        key = base64.b64encode(os.urandom(16)).decode()
        client.sendall(
            f"GET {path} HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n".encode()
        )
        head = b""
        while not head.endswith(b"\r\n\r\n"):
            head += read_exactly(client, 1)
        assert head.startswith(b"HTTP/1.1 101"), head
        for message in messages:
            if isinstance(message, bytes):
                client.sendall(message)
                continue
            opcode, payload = message
            assert len(payload) < 126
            mask = os.urandom(4)
            masked = bytes(byte ^ mask[i % 4] for i, byte in enumerate(payload))
            client.sendall(bytes([0x80 | opcode, 0x80 | len(payload)]) + mask + masked)
        frames = []
        while len(frames) < answers:
            first, size = read_exactly(client, 2)
            if size == 126:
                size = struct.unpack(">H", read_exactly(client, 2))[0]
            elif size == 127:
                size = struct.unpack(">Q", read_exactly(client, 8))[0]
            payload = read_exactly(client, size)
            if first & 15 == 8:
                frames.append((struct.unpack(">H", payload[:2])[0], payload[2:].decode()))
                break
            frames.append(payload)
        return frames


def check_websockets(binary, extension, port):
    setup = """
CREATE STREAM echo WS '/echo' AS SELECT $message AS m;
CREATE STREAM number WS '/number' AS SELECT $message::INT AS n;
CREATE STREAM fails WS '/fails' AS SELECT error($message) AS m;
CREATE STREAM fails_long WS '/fails-long' AS SELECT error(repeat('é', 200)) AS m, $message AS x;
CREATE STREAM large WS '/large' AS SELECT repeat('x', $message::INT) AS m;
CREATE STREAM feed WS '/feed' AS SELECT range AS i FROM range(2);
"""
    server = Server(binary, extension, port, setup, ", max_response_bytes := 100000")
    try:
        assert websocket(port, "/echo", [(1, "é".encode()), (1, b"")], 2) == [
            b'{"m":"\xc3\xa9"}',
            b'{"m":""}',
        ]
        # A frame marked as text has to be UTF-8; a binary one gets an answer instead.
        assert websocket(port, "/echo", [(1, b"\xff\xfe")], 1)[0][0] == 1007
        answer = json.loads(websocket(port, "/echo", [(2, b"\x00\xff")], 1)[0])
        assert answer["detail"][0]["loc"] == ["body", "message"], answer
        # A message that does not fit is answered and the session goes on.
        refused, accepted = websocket(port, "/number", [(1, b"x"), (1, b"4")], 2)
        assert json.loads(refused)["detail"][0]["type"] == "int_parsing"
        assert accepted == b'{"n":4}'
        # A handler that fails ends it, with a reason that fits into a Close frame and is cut between letters.
        assert websocket(port, "/fails", [(1, b"late")], 1) == [(1011, "Invalid Input Error: late")]
        code, reason = websocket(port, "/fails-long", [(1, b"x")], 1)[0]
        assert code == 1011 and 120 <= len(reason.encode()) <= 123 and reason.endswith("é"), (code, reason)
        # The byte limit counts the whole session.
        first, closed = websocket(port, "/large", [(1, b"60000"), (1, b"60000")], 2)
        assert len(first) > 60000 and closed == (
            1009,
            "Response exceeds configured byte limit",
        ), closed
        assert websocket(port, "/feed", [], 3) == [b'{"i":0}', b'{"i":1}', (1000, "")]
        # What RFC 6455 does not allow is answered with the code that says so.
        for frames, code in (
            ([(8, struct.pack(">H", 1005))], 1002),
            ([(8, struct.pack(">H", 999))], 1002),
            ([(8, b"x")], 1002),
            ([(8, struct.pack(">H", 1000) + b"\xff")], 1007),
            ([bytes([0x81, 1]) + b"x"], 1002),  # not masked
            ([bytes([0xC1, 0x80, 0, 0, 0, 0])], 1002),  # a reserved bit
            ([(3, b"")], 1002),  # an unknown opcode
            ([bytes([0x81, 0xFF]) + struct.pack(">Q", 17 << 20) + b"\0" * 100000], 1009),
            ([(8, struct.pack(">H", 4000) + b"bye")], 4000),
        ):
            assert websocket(port, "/echo", frames, 1)[0][0] == code, frames
        upgrade = {
            "Upgrade": "websocket",
            "Connection": "Upgrade",
            "Sec-WebSocket-Key": "dGhlIHNhbXBsZSBub25jZQ==",
            "Sec-WebSocket-Version": "12",
        }
        status, headers, _ = server.request("GET", "/echo", upgrade)
        assert (status, headers["Sec-WebSocket-Version"]) == (426, "13"), headers
    finally:
        server.close()


def check_reasons(binary, extension, port):
    """What the client is not told, stderr says, and only once."""
    setup = """
CREATE STREAM fails WS '/fails' AS SELECT error('secret path ' || $message) AS m;
CREATE ROUTE late GET '/late' AS SELECT error('late handler') AS a;
CREATE TABLE written(i INTEGER);
CREATE ROUTE many POST '/many' AS INSERT INTO written SELECT range FROM range(100000) RETURNING i;
CREATE GROUP guarded WITH (prefix='/g');
CREATE ROUTE inside GET '/a' GROUP guarded AS SELECT 1 AS a;
CREATE MIDDLEWARE license BEFORE GROUP guarded AS SELECT error('license table is empty') AS allow;
"""
    with tempfile.TemporaryFile("w+") as log:
        server = Server(binary, extension, port, setup, ", hide_errors := true, max_response_bytes := 100000", log)
        try:
            assert websocket(port, "/fails", [(1, b"x")], 1) == [(1011, "Internal Server Error")]
            assert server.request("GET", "/late")[0] == 500
            # An answer over the limit undoes the write it was about.
            assert server.request("POST", "/many")[0] == 507
            assert server.sql("SELECT count(*) FROM written;") == ["0"]
            assert server.request("GET", "/g/a")[::2] == (500, b'{"detail":"Middleware execution failed"}')
        finally:
            server.close()
        log.seek(0)
        written = log.read()
    assert "secret path x" in written, written
    assert 'middleware "license" failed' in written and "license table is empty" in written, written
    assert written.count("late handler") == 1 and "→ 422" not in written, written


def check_replay(binary, extension, port):
    before = """
CREATE OR REPLACE ROUTE lines GET '/lines' FORMAT NDJSON AS SELECT range AS id, 'x' AS api_key FROM range(2);
CREATE OR REPLACE ROUTE form GET '/form' FORMAT CSV AS SELECT 1 AS a;
CREATE OR REPLACE ROUTE moved GET '/moved' STATUS 302 AS SELECT '/to?x=1' AS location;
CREATE OR REPLACE ROUTE login GET '/login' STATUS 302 AS SELECT '/to?token=abc&x=1' AS location;
CREATE OR REPLACE ROUTE again GET '/again' STATUS 302 AS SELECT '/to?token=abc&x=1' AS location;
CREATE OR REPLACE ROUTE page GET '/page' AS SELECT '<p>1</p>' AS html;
CREATE OR REPLACE ROUTE large GET '/large' AS SELECT repeat('z', 200000) AS z;
CREATE OR REPLACE ROUTE shape GET '/shape' AS SELECT 1 AS id, {'b': [1]} AS st, 'n' AS nm;
CREATE OR REPLACE ROUTE head GET '/head' PARAM x_tenant VARCHAR HEADER AS SELECT $x_tenant AS t;
CREATE OR REPLACE ROUTE cookie GET '/cookie' PARAM sess VARCHAR COOKIE AS SELECT length($sess) AS n;
CREATE OR REPLACE ROUTE secret GET '/secret' PARAM x_api_key VARCHAR HEADER AS SELECT length($x_api_key) AS n;
"""
    after = """
CREATE OR REPLACE ROUTE lines GET '/lines' FORMAT NDJSON AS SELECT range AS id, 'x' AS api_key FROM range(3);
CREATE OR REPLACE ROUTE form GET '/form' AS SELECT 1 AS a;
CREATE OR REPLACE ROUTE moved GET '/moved' STATUS 302 AS SELECT '/to?x=2' AS location;
CREATE OR REPLACE ROUTE login GET '/login' STATUS 302 AS SELECT '/somewhere-else' AS location;
CREATE OR REPLACE ROUTE again GET '/again' STATUS 302 AS SELECT '/to?token=xyz&x=1' AS location;
CREATE OR REPLACE ROUTE page GET '/page' AS SELECT '<p>2</p>' AS html;
CREATE OR REPLACE ROUTE large GET '/large' AS SELECT repeat('y', 200000) AS z;
CREATE OR REPLACE ROUTE shape GET '/shape' AS SELECT '1' AS id, {'b': [1, 2]} AS st;
"""
    verdicts = "SELECT route, outcome, detail FROM quackapi_replay() ORDER BY id;"
    server = Server(binary, extension, port, before)
    try:
        server.sql("FROM quackapi_record();")
        for path in ("/lines", "/form", "/moved", "/login", "/again", "/page", "/large", "/shape"):
            server.request("GET", path)
        server.request("GET", "/head", {"X-Tenant": "acme"})
        server.request("GET", "/cookie", {"Cookie": "sess=s1"})
        server.request("GET", "/secret", {"X-Api-Key": "k123456"})
        time.sleep(0.3)
        recorded = server.sql("SELECT answer FROM quackapi_recorded() WHERE route = 'lines';")
        assert recorded == [
            '{"id":0,"api_key":"[left out]"}',
            '{"id":1,"api_key":"[left out]"}',
        ], recorded
        assert server.sql("SELECT headers['x-tenant'] FROM quackapi_recorded() WHERE route = 'head';") == ["acme"]
        kept = [
            "cookie|skipped|recorded without its secrets: parameter sess",
            "secret|skipped|recorded without its secrets: parameter x_api_key",
        ]
        same = [
            f"{route}|same|NULL"
            for route in ("lines", "form", "moved", "login", "again", "page", "large", "shape", "head")
        ]
        answers = server.sql(verdicts)
        assert answers == same + kept, answers
        server.sql(after)
        answers = server.sql(verdicts)
        assert (
            answers
            == [
                "lines|changed|the text differs",
                "form|changed|content type is application/json, was text/csv; charset=utf-8",
                "moved|changed|location is /to?x=2, was /to?x=1",
                "login|changed|location is /somewhere-else, was /to?token=%5Bleft+out%5D&x=1",
                "again|same|NULL",
                "page|changed|the text differs",
                "large|changed|the answer differs; only its hash was recorded, so there are no details",
                'shape|changed|$[0].id is "1", was 1; $[0].st.b has 2 items, was 1; $[0].nm is gone',
                "head|same|NULL",
            ]
            + kept
        ), answers
    finally:
        server.close()


def check_static(binary, extension, port, folder):
    root = Path(folder) / "site"
    for path, text in {
        "index.html": "home",
        "a.txt": "text",
        "sub/index.html": "sub",
        "sub/404.html": "missing",
        "sp ace é.txt": "spaces",
        ".git/config": "hidden",
        ".well-known/a": "known",
    }.items():
        (root / path).parent.mkdir(parents=True, exist_ok=True)
        (root / path).write_text(text)
    (Path(folder) / "outside.txt").write_text("outside")
    os.symlink(Path(folder) / "outside.txt", root / "leak.txt")
    os.symlink("a.txt", root / "inside.txt")
    setup = f"""
CREATE STATIC f '/f/' FROM '{root}/' WITH (max_age='1h');
CREATE STATIC sub '/f/x' FROM '{root}/sub' WITH (fallback=true);
CREATE STATIC app '/app' FROM '{root}' WITH (fallback=true);
"""
    server = Server(binary, extension, port, setup)
    try:
        for path, location in (("/f", "/f/"), ("/f/sub", "/f/sub/"), ("/f/x", "/f/x/")):
            status, headers, _ = server.request("GET", path)
            assert (status, headers["Location"]) == (307, location), (
                path,
                status,
                headers,
            )
        for path, text in {
            "/f/": b"home",
            "/f/a.txt?x=1": b"text",
            "/f/sub/": b"sub",
            "/f/inside.txt": b"text",
            "/f/.well-known/a": b"known",
            "/f/sp%20ace%20%C3%A9.txt": b"spaces",
        }.items():
            status, _, body = server.request("GET", path)
            assert (status, body) == (200, text), (path, status, body)
        for path in (
            "/f/leak.txt",
            "/f/.git/config",
            "/f/%2e%2e/outside.txt",
            "/f/..%2foutside.txt",
            "/f/a.txt/",
            "/f/a.txt%00",
            "/f//a.txt",
            "/f/%zz",
            "/fx",
        ):
            assert server.request("GET", path)[0] == 404, path
        page = {"Accept": "text/html"}
        assert server.request("GET", "/app/users/7", page)[::2] == (200, b"home")
        assert server.request("GET", "/f/x/users/7", page)[::2] == (404, b"missing")
        assert server.request("GET", "/app/users/7")[0] == 404
        assert server.request("GET", "/f/a.txt", {"If-None-Match": "*"})[::2] == (
            304,
            b"",
        )
        assert server.request("GET", "/f/a.txt", {"If-Modified-Since": "nonsense"})[0] == 200
        status, headers, _ = server.request("POST", "/f/a.txt")
        assert (status, headers["Allow"]) == (405, "GET, HEAD")
    finally:
        server.close()


class Upstream(http.server.BaseHTTPRequestHandler):
    answers = {
        "/arrow": (200, "application/vnd.apache.arrow.stream", b"garbage"),
        "/parquet": (200, "application/vnd.apache.parquet", b"PAR1garbage"),
        "/bytes": (200, "text/plain", b"\xff\xfe"),
        "/error": (500, "text/plain", b"oops"),
    }

    def do_POST(self):
        self.rfile.read(int(self.headers["Content-Length"]))
        self.do_GET()

    def do_GET(self):
        status, media, body = self.answers.get(self.path, (200, "application/json", b""))
        if not body:
            body = json.dumps(
                {"path": self.path, "accept": self.headers["Accept"], "type": self.headers.get_all("Content-Type")}
            ).encode()
        self.send_response(status)
        self.send_header("Content-Type", media)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def check_outbound(binary, extension, port):
    upstream = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upstream)
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    address = f"http://127.0.0.1:{upstream.server_port}"
    server = Server(binary, extension, port, "")
    try:
        # A body that cannot be decoded is in the receipt: the status and the bytes stay.
        receipt = "SELECT status, error, rows IS NULL, octet_length(body_blob) FROM quackapi_get"
        for path, wanted, answer in (
            ("/arrow", "arrow", "200|could not read Arrow IPC schema|true|7"),
            ("/parquet", "parquet", "200|Parquet response decode failed|true|11"),
        ):
            got = server.sql(f"{receipt}('{address}{path}', response_format := '{wanted}');")
            assert got == [answer], got
        got = server.sql(f"SELECT status, error FROM quackapi_get('{address}/x', response_format := 'arrow');")
        assert got == ["200|response Content-Type does not match response_format"], got
        got = server.sql(f"SELECT status, reason, body FROM quackapi_get('{address}/error');")
        assert got == ["500|Internal Server Error|oops"], got
        got = server.sql(f"SELECT body IS NULL, hex(body_blob) FROM quackapi_get('{address}/bytes');")
        assert got == ["true|FFFE"], got
        # A wildcard that allows the format is narrowed to it.
        got = server.sql(
            f"SELECT body::JSON->>'accept' FROM quackapi_get('{address}/x', response_format := 'arrow', "
            "headers := MAP{'Accept': 'application/*;q=0.5, */*;q=0'});"
        )
        assert got == ["application/vnd.apache.arrow.stream"], got
        got = server.sql(f"SELECT body::JSON->>'path' FROM quackapi_get('{address}/a?x=é z#part');")
        assert got == ["/a?x=%C3%A9+z"], got
        # Without a path, the address means "/".
        for end, path in (("", "/"), ("?q=1", "/?q=1")):
            got = server.sql(f"SELECT status, body::JSON->>'path' FROM quackapi_get('{address}{end}');")
            assert got == [f"200|{path}"], got
        # The caller's Content-Type is sent, once, and the argument wins over the header.
        for arguments, media in (
            ("headers := MAP{'content-type': 'text/csv'}", "text/csv"),
            ("content_type := 'text/plain', headers := MAP{'Content-Type': 'text/csv'}", "text/plain"),
            ("headers := MAP{'X-A': 'b'}", "application/json"),
        ):
            got = server.sql(f"SELECT body::JSON->>'type' FROM quackapi_post('{address}/x', 'x', {arguments});")
            assert got == [f'["{media}"]'], got
        got = server.sql(
            f"SELECT (quackapi_post('{address}/x', 'x', 'text/plain', MAP{{'Content-Type': 'text/csv'}})).body::JSON->>'type';"
        )
        assert got == ['["text/plain"]'], got
        # A header that cannot be sent is told at once, not after the timeout.
        started = time.monotonic()
        for call in (
            f"quackapi_get('{address}/x', headers := MAP{{'Authorization': E'Bearer x\\n'}}, timeout_ms := 15000)",
            f"quackapi_post('{address}/x', 'x', headers := MAP{{'A b': 'c'}}, timeout_ms := 15000)",
        ):
            assert server.sql(f"SELECT status, error FROM {call};") == ["0|Invalid headers"], call
        assert time.monotonic() - started < 10
        got = server.sql(f"SELECT status, error FROM quackapi_post('{address}/x', 'x', content_type := E'a\\nb');")
        assert got == ["0|quackapi_post content_type must not have a line break in it"], got
    finally:
        server.close()
        upstream.shutdown()


def raw_answer(port, request):
    """One raw request over a socket; returns (status, headers dict, body bytes)."""
    with socket.create_connection(("127.0.0.1", port), timeout=15) as client:
        client.sendall(request)
        head = b""
        while not head.endswith(b"\r\n\r\n"):
            part = client.recv(1)
            if not part:
                raise ConnectionError("closed before the head ended")
            head += part
        status = int(head.split(b" ", 2)[1])
        headers = {}
        for line in head.decode("latin-1").split("\r\n")[1:]:
            if ": " in line:
                name, value = line.split(": ", 1)
                headers[name.lower()] = value
        return status, headers, read_exactly(client, int(headers["content-length"]))


def check_table_query_unicode(binary, extension, port):
    """A query parameter name that is not UTF-8 still gets a 422 that is JSON.

    The name reaches the validation error twice: once in the loc of an unknown parameter, once inside the
    message for a sort by an unknown column. Either echo used to carry the raw byte into the body, so the
    answer claimed application/json and was not JSON. The fuzzer caught it as a crash.

    A lone byte is not the whole story: a lead byte of a multi-byte sequence (0xEB here) used to eat the
    byte after it when the body was repaired as a whole, including the closing quote, so the answer was
    still not JSON. Each bad byte is a question mark now, and the quote survives.
    """
    setup = """
CREATE TABLE pets (id INTEGER PRIMARY KEY, name VARCHAR, tags VARCHAR[]);
INSERT INTO pets VALUES (1, 'Ada', ['a']), (2, 'Bo', NULL);
CREATE API FOR TABLE pets;
"""
    server = Server(binary, extension, port, setup)
    try:
        status, headers, body = raw_answer(port, b"GET /pets?tags_\xbd_isnull=false HTTP/1.1\r\nHost: x\r\n\r\n")
        assert status == 422, (status, body)
        assert headers["content-type"].startswith("application/json"), headers
        answer = json.loads(body)
        assert answer == {
            "detail": [
                {
                    "loc": ["query", "tags_?_isnull"],
                    "msg": "Unknown query parameter",
                    "type": "extra_forbidden",
                }
            ]
        }, answer
        status, _, body = raw_answer(port, b"GET /pets?sort=\xbd HTTP/1.1\r\nHost: x\r\n\r\n")
        assert status == 422, (status, body)
        answer = json.loads(body)
        assert answer == {
            "detail": [
                {
                    "loc": ["query", "sort"],
                    "msg": 'Cannot sort by "?"',
                    "type": "value_error",
                }
            ]
        }, answer
        status, _, body = raw_answer(port, b"GET /pets?title__iconatis\xeb=Tast HTTP/1.1\r\nHost: x\r\n\r\n")
        assert status == 422, (status, body)
        answer = json.loads(body)
        assert answer == {
            "detail": [
                {
                    "loc": ["query", "title__iconatis?"],
                    "msg": "Unknown query parameter",
                    "type": "extra_forbidden",
                }
            ]
        }, answer
        status, _, body = raw_answer(port, b"GET /pets?title__icontai\xebs=Tast&sort=\xeb HTTP/1.1\r\nHost: x\r\n\r\n")
        assert status == 422, (status, body)
        answer = json.loads(body)
        assert answer == {
            "detail": [
                {
                    "loc": ["query", "title__icontai?s"],
                    "msg": "Unknown query parameter",
                    "type": "extra_forbidden",
                },
                {
                    "loc": ["query", "sort"],
                    "msg": 'Cannot sort by "?"',
                    "type": "value_error",
                },
            ]
        }, answer
    finally:
        server.close()


def main():
    binary, extension = sys.argv[1:3]
    port = int(sys.argv[3]) if len(sys.argv) > 3 else 18761
    check_websockets(binary, extension, port)
    check_replay(binary, extension, port + 1)
    with tempfile.TemporaryDirectory() as folder:
        check_static(binary, extension, port + 2, folder)
    check_outbound(binary, extension, port + 3)
    check_reasons(binary, extension, port + 4)
    check_table_query_unicode(binary, extension, port + 5)
    print("PASS: WebSocket errors, replay verdicts, static file edges and outbound receipts")


if __name__ == "__main__":
    main()
