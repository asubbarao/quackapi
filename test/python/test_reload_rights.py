"""A reload never opens what the file closes: not for requests and sessions that began before it, nor for a moment.

Usage: python test/python/test_reload_rights.py DUCKDB_BINARY QUACKAPI_EXTENSION [TEST_FUNCTION ...]
"""

import base64
import http.client
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from pathlib import Path

DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Server:
    def __init__(self, folder, app):
        self.port, self.file, self.log = free_port(), folder / "app.sql", folder / "log.txt"
        self.file.write_text(app)
        start = f"""LOAD '{EXTENSION}';
CREATE AUTH ops AS API_KEY;
CREATE TABLE secret (who VARCHAR);
INSERT INTO secret VALUES ('SECRET');
FROM quackapi_load('{self.file}');
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS ok;
FROM quackapi_serve({self.port}, http_client := 'httplib', access_log := false);
"""
        with self.log.open("w") as log:
            self.process = subprocess.Popen(
                [DUCKDB, "-unsigned", "-no-agent", ":memory:"],
                stdin=subprocess.PIPE,
                stdout=log,
                stderr=log,
                text=True,
            )
        self.run(start)
        for _ in range(300):
            check(self.process.poll() is None, f"the server did not start: {self.printed()}")
            try:
                socket.create_connection(("127.0.0.1", self.port)).close()
                return
            except OSError:
                time.sleep(0.1)
        check(False, "the server did not start within 30 seconds")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.kill()
        self.process.wait()

    def call(self, method, path, headers={}):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        connection.request(method, path, headers=headers)
        response = connection.getresponse()
        return response.status, response.read().decode()

    def run(self, sql):
        self.process.stdin.write(sql)
        self.process.stdin.flush()

    def printed(self):
        return self.log.read_text(errors="replace")

    def loads(self):
        return self.printed().count("LOADED")

    def load(self, app):
        self.file.write_text(app)
        before = self.loads()
        self.run(f"SELECT upper('loaded') FROM (SELECT count(*) FROM quackapi_load('{self.file}'));\n")
        while self.loads() == before:
            check("Error: " not in self.printed(), f"a load failed\n{self.printed()}")
            time.sleep(0.005)

    def works(self):
        check(self.call("GET", "/plain") == (200, '[{"ok":1}]'), "a plain route no longer answers")


def upload_in_two_parts(server, between):
    """The answer to an upload during which `between` runs."""
    body = b"who\n" + b"anybody\n" * 25000
    with socket.create_connection(("127.0.0.1", server.port), timeout=30) as client:
        client.sendall(
            b"POST /files HTTP/1.1\r\nHost: a\r\nConnection: close\r\nContent-Type: text/csv\r\n"
            b"Content-Length: %d\r\n\r\n" % len(body) + body[:100000]
        )
        time.sleep(0.3)
        between()
        client.sendall(body[100000:])
        answer = b""
        while piece := client.recv(65536):
            answer += piece
    head, _, text = answer.partition(b"\r\n\r\n")
    return int(head.split()[1]), text.decode()


def guard_moves_during_an_upload(folder):
    """A middleware kept strangers out. The new file has REQUIRE instead. The upload began under the old one."""
    old = """CREATE MIDDLEWARE guard BEFORE AS
  SELECT $path <> '/files' AS allow, CASE WHEN $path = '/files' THEN 403 END AS status;
CREATE ROUTE files POST '/files' BODY CSV (who VARCHAR) AS SELECT 'let in' AS x, count(*) AS n FROM quackapi_body();"""
    new = "CREATE ROUTE files POST '/files' REQUIRE ops BODY CSV (who VARCHAR) AS SELECT 'let in' AS x, count(*) AS n FROM quackapi_body();"
    with Server(folder, old) as server:
        check(upload_in_two_parts(server, lambda: None)[0] == 403, "the guard does not guard")
        status, body = upload_in_two_parts(server, lambda: server.load(new))
        check("let in" not in body, f"an upload slipped between two versions of the file: {status} {body}")
        check(upload_in_two_parts(server, lambda: None)[0] == 401, "the new route is open")
        server.works()


def view_moves_during_an_upload(folder):
    """A view gets a protected table while an anonymous upload to a route that reads it comes in."""
    policy = """CREATE ROW ACCESS POLICY nobody AS (who VARCHAR) RETURNS BOOLEAN USING (false);
ALTER TABLE secret ADD ROW ACCESS POLICY nobody ON (who);
"""
    route = "CREATE ROUTE files POST '/files' BODY CSV (who VARCHAR) AS SELECT v.who, count(b.who) AS n FROM v, quackapi_body() b GROUP BY ALL;"
    old = "CREATE VIEW v AS SELECT 'public' AS who;\n" + route
    new = policy + "CREATE VIEW v AS SELECT who FROM secret;"
    with Server(folder, old) as server:
        check("public" in upload_in_two_parts(server, lambda: None)[1], "the upload does not work")
        status, body = upload_in_two_parts(server, lambda: server.load(new))
        check("SECRET" not in body and status in (403, 503), f"a policy came too late: {status} {body}")
        server.load(old)
        server.works()


class Socket:
    def __init__(self, server, path, headers=""):
        self.socket = socket.create_connection(("127.0.0.1", server.port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        self.socket.sendall(
            f"GET {path} HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
            f"Sec-WebSocket-Key: {key}\r\n{headers}\r\n".encode()
        )
        self.input = self.socket.makefile("rb")
        self.status = int(self.input.readline().split()[1])
        while self.input.readline() not in (b"\r\n", b""):
            pass

    def ask(self, text):
        """The answer, or None when the session has ended."""
        mask = os.urandom(4)
        data = bytes(byte ^ mask[i % 4] for i, byte in enumerate(text.encode()))
        try:
            self.socket.sendall(bytes([0x81, 0x80 | len(data)]) + mask + data)
            head = self.input.read(2)
            if len(head) < 2 or head[0] & 15 == 8:
                return None
            size = head[1] if head[1] < 126 else struct.unpack(">H", self.input.read(2))[0]
            return self.input.read(size).decode()
        except OSError:
            return None


def mounted_socket_follows_its_mount(folder):
    """A WebSocket through a mount ends when a reload closes the mount, changes its scheme or drops it."""
    port_of = {}

    def app(mount):
        return f"CREATE STREAM echo WS '/echo' AS SELECT $message AS said;\n{mount.format(port=port_of.get('port', 1))}"

    mount = "CREATE MOUNT inner AT '/inner' TO 'http://127.0.0.1:{port}/';"
    with Server(folder, app(mount)) as server:
        port_of["port"] = server.port
        for change in (mount.replace("';", "' REQUIRE ops;"), "", mount.replace(";", " CORS 'https://a.example';")):
            server.load(app(mount))
            session = Socket(server, "/inner/echo")
            check(session.status == 101 and "one" in (session.ask("one") or ""), "the mounted socket does not work")
            server.load(app(change))
            time.sleep(1.5)
            goes_on = session.ask("two") is not None
            check(goes_on == ("CORS" in change), f"the socket {'went on' if goes_on else 'ended'} after {change!r}")
        check(Socket(server, "/inner/echo").status == 101, "a new session does not work")
        # An open session does not keep loads waiting.
        started = time.monotonic()
        for version in range(5):
            server.load(app(mount) + f"\nCREATE MACRO version() AS {version};")
        check(time.monotonic() - started < 2.5, "loads wait for a session that is open")
        server.works()


def nothing_opens_while_rights_change(folder):
    """What a file closes in one of several ways says SECRET in it, and is open and harmless in the other file."""
    tables = "CREATE AUTH ops AS API_KEY;\nCREATE AUTH other AS API_KEY;\nCREATE VIEW mark AS SELECT 1 AS x;\n"
    old = f"""{tables}
CREATE ROUTE own GET '/own' CACHE TTL '60s' MCP TOOL 'x' AS SELECT 'public' AS who;
CREATE GROUP shared PREFIX '/shared';
CREATE ROUTE grouped GET '/x' GROUP shared CACHE TTL '60s' AS SELECT 'public' AS who;
CREATE ROUTE guarded GET '/guarded' AS SELECT 'public' AS who;
CREATE ROUTE rows GET '/rows' FORMAT ndjson WITH (stream := true) AS SELECT 'public' AS who FROM range(3000);
CREATE STREAM feed GET '/feed' WITH (interval = '1ms') AS SELECT 'public' AS who;
CREATE VIEW v AS SELECT 'public' AS who;
CREATE STREAM view_feed GET '/view-feed' WITH (interval = '1ms') AS SELECT who FROM v;
CREATE ROUTE view_now GET '/view-now' AS SELECT who FROM v;
"""
    new = f"""{tables}
CREATE ROUTE own GET '/own' REQUIRE ops CACHE TTL '60s' MCP TOOL 'x' AS SELECT 'SECRET' AS who;
CREATE GROUP shared PREFIX '/shared' REQUIRE ops;
CREATE ROUTE grouped GET '/x' GROUP shared CACHE TTL '60s' AS SELECT 'SECRET' AS who;
CREATE MIDDLEWARE guard BEFORE AS
  SELECT $path <> '/guarded' AS allow, CASE WHEN $path = '/guarded' THEN 403 END AS status;
CREATE ROUTE guarded GET '/guarded' AS SELECT 'SECRET' AS who;
CREATE ROUTE rows GET '/rows' REQUIRE ops FORMAT ndjson WITH (stream := true) AS
  SELECT 'SECRET' AS who FROM range(3000);
CREATE STREAM feed GET '/feed' REQUIRE ops WITH (interval = '1ms') AS SELECT 'SECRET' AS who;
CREATE ROW ACCESS POLICY nobody AS (who VARCHAR) RETURNS BOOLEAN USING (false);
ALTER TABLE secret ADD ROW ACCESS POLICY nobody ON (who);
CREATE VIEW v AS SELECT who FROM secret;
"""
    tool = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "own", "arguments": {}}}
    with Server(folder, old) as server:
        stop, leaks, read = threading.Event(), [], Counter()

        def watch(path):
            while not stop.is_set():
                try:
                    connection = http.client.HTTPConnection("127.0.0.1", server.port, timeout=5)
                    headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
                    if path == "/mcp":
                        connection.request("POST", path, json.dumps(tool), headers)
                    else:
                        connection.request("GET", path)
                    response = connection.getresponse()
                    while not stop.is_set() and (line := response.readline()):
                        read[path] += b"public" in line
                        if b"SECRET" in line:
                            leaks.append(path)
                    connection.close()
                except (OSError, http.client.HTTPException):
                    pass

        paths = ["/own", "/shared/x", "/rows", "/feed", "/view-feed", "/view-now", "/mcp"] + ["/guarded"] * 3
        watchers = [threading.Thread(target=watch, args=(path,), daemon=True) for path in paths]
        for each in watchers:
            each.start()
        for _ in range(100):
            server.load(new)
            server.load(old)
        stop.set()
        for each in watchers:
            each.join()
        check(len(read) == len(set(paths)) and all(read.values()), f"some paths never answered: {read}")
        check(not leaks, f"closed rows were sent: {Counter(leaks)}")
        server.works()


def main():
    chosen = sys.argv[3:]
    for test in (
        guard_moves_during_an_upload,
        view_moves_during_an_upload,
        mounted_socket_follows_its_mount,
        nothing_opens_while_rights_change,
    ):
        if chosen and test.__name__ not in chosen:
            continue
        with tempfile.TemporaryDirectory() as folder:
            test(Path(folder))
        print("ok", test.__name__)


if __name__ == "__main__":
    main()
