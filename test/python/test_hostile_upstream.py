"""Other servers that answer wrongly, slowly or without end, called by quackapi_fetch and reached through a mount.

Usage: python test/python/test_hostile_upstream.py DUCKDB_BINARY QUACKAPI_EXTENSION

The https part needs httpfs, from HTTPFS=<file> or installed; without it that part is left out.
"""

import http.client
import http.server
import json
import os
import re
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

PORT, HOSTILE, ELSEWHERE = 29391, 29392, 29393
BUSY = "http://127.0.0.1:%d" % HOSTILE
SWITCHED = b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n"
UPGRADE = "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
seen = []
left = []


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def ok(connection, body=b"ok", status=b"200 OK", headers=b""):
    connection.sendall(b"HTTP/1.1 %s\r\n%sContent-Length: %d\r\n\r\n%s" % (status, headers, len(body), body))


def answer(connection, port, head, path):
    """False closes the connection."""
    path, _, query = path.partition("?")
    path = path.rsplit("/", 1)[-1]
    send = connection.sendall
    if path == "continue":
        while True:
            send(b"HTTP/1.1 100 Continue\r\n\r\n" * 100)
    elif path == "early":
        send(b"HTTP/1.1 103 Early Hints\r\nLink: </a.css>; rel=preload\r\n\r\n" * 2)
        ok(connection, b"final")
    elif path == "switched":
        send(SWITCHED + b"raw")
        return False
    elif path == "drip":
        send(b"HTTP/1.1 200 OK\r\n")
        while True:
            send(b"a")
            time.sleep(0.1)
    elif path == "moved":
        ok(connection, b"moved", b"307 Temporary Redirect", b"Location: %s\r\n" % query.encode())
    elif path == "more":
        ok(connection)
        time.sleep(0.1)
        ok(connection, b"not asked for")
    elif path == "odd":
        ok(connection, b"", b"999 Request denied")
    elif path == "silent":
        connection.recv(1)
        left.append(port)
        return False
    elif path in ("names", "lines"):
        send(b"HTTP/1.1 200 OK\r\n\r\n")
        part = b"event: %s\ndata\n\n" % (b"e" * 1_000_000) if path == "names" else b"\n" * 1_000_000
        while True:
            send(part)
    elif path == "ws":
        send(b"HTTP/1.1 103 Early Hints\r\n\r\n" + SWITCHED + b"hello")
        return False
    else:
        ok(connection)
    return True


def serve(port):
    listener = socket.create_server(("127.0.0.1", port), backlog=100)

    def talk(connection):
        with connection:
            waiting = b""
            try:
                while True:
                    while b"\r\n\r\n" not in waiting:
                        part = connection.recv(65536)
                        if not part:
                            return
                        waiting += part
                    head, waiting = waiting.split(b"\r\n\r\n", 1)
                    length = re.search(rb"(?i)content-length: *(\d+)", head)
                    length = int(length.group(1)) if length else 0
                    while len(waiting) < length:
                        waiting += connection.recv(65536)
                    waiting = waiting[length:]
                    seen.append((port, head.decode("latin-1")))
                    if not answer(connection, port, head, head.split(b" ")[1].decode("latin-1")):
                        return
            except OSError:
                pass

    def accept():
        while True:
            threading.Thread(target=talk, args=(listener.accept()[0],), daemon=True).start()

    threading.Thread(target=accept, daemon=True).start()


class Shell:
    def __init__(self, binary, extension):
        self.command = [binary, "-unsigned", "-no-agent", "-init", "/dev/null", "-json"]
        self.load = f"LOAD '{extension}';\n"

    def run(self, sql, timeout=20):
        ran = subprocess.run(self.command, input=self.load + sql, capture_output=True, text=True, timeout=timeout)
        return ran.stdout, ran.stderr

    def rows(self, sql):
        out, problem = self.run(sql)
        check(not problem, f"{sql}\n{problem}")
        return [json.loads(line) for line in re.split(r"(?<=\])\n(?=\[)", out.strip())]


def check_calls(shell):
    # An answer that never begins ends the call, whether the bytes come fast or slowly.
    for path in ("continue", "drip"):
        started = time.monotonic()
        row = shell.rows(f"SELECT status, error FROM quackapi_fetch('GET', '{BUSY}/{path}', timeout_ms := 1000);")[0][0]
        check(row["status"] == 0 and row["error"] and time.monotonic() - started < 5, (path, row))

    row = shell.rows(f"SELECT status, body FROM quackapi_fetch('GET', '{BUSY}/early');")[0][0]
    check(row == {"status": 200, "body": "final"}, row)
    row = shell.rows(f"SELECT status FROM quackapi_fetch('GET', '{BUSY}/odd');")[0][0]
    check(row["status"] == 999, row)

    # Keys stay with the server that the caller named.
    seen.clear()
    keys = "MAP {'Authorization': 'a', 'X-Api-Key': 'k', 'Cookie': 'c', 'Idempotency-Key': 'i', 'Accept': 'text/x'}"
    shell.rows(f"SELECT status FROM quackapi_fetch('POST', '{BUSY}/moved?http://127.0.0.1:{ELSEWHERE}/', '1', {keys});")
    check([port for port, _ in seen] == [HOSTILE, ELSEWHERE], seen)
    names = {line.split(":")[0].lower() for line in seen[1][1].split("\r\n")[1:]}
    check(names == {"host", "accept", "content-type", "content-length", "idempotency-key"}, names)

    # The body stays one body, whatever length the caller's headers claim.
    seen.clear()
    framing = "MAP {'content-Length': '0', 'Transfer-Encoding': 'chunked'}"
    shell.rows(
        f"SELECT status FROM quackapi_fetch('POST', '{BUSY}/', 'GET /inner HTTP/1.1' || repeat(chr(13) || chr(10), 2), {framing});"
    )
    check(len(seen) == 1 and "chunked" not in seen[0][1], seen)

    # What a server sends without being asked, here while another call waits, is not the answer to the next request.
    results = shell.rows(
        f"SELECT body FROM quackapi_fetch('GET', '{BUSY}/more');"
        f"SELECT status FROM quackapi_fetch('GET', 'http://127.0.0.1:{ELSEWHERE}/drip', timeout_ms := 500);"
        f"SELECT body FROM quackapi_fetch('GET', '{BUSY}/plain');"
    )
    check(results == [[{"body": "ok"}], [{"status": 0}], [{"body": "ok"}]], results)


def check_https(shell):
    """httpfs refuses parameters that were changed after it made them."""
    httpfs = os.environ.get("HTTPFS", "httpfs")
    if shell.run(f"LOAD '{httpfs}';", 60)[1]:
        print("https: left out, no httpfs")
        return
    out, problem = shell.run(
        f"LOAD '{httpfs}'; SELECT status, error FROM quackapi_fetch('GET', 'https://1.1.1.1:1/', public_only := true, "
        "timeout_ms := 1000);"
    )
    check(not problem and json.loads(out)[0]["error"], (out, problem))

    with tempfile.TemporaryDirectory() as folder:
        certificate, key = folder + "/cert.pem", folder + "/key.pem"
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=localhost"]
            + ["-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout", key, "-out", certificate],
            check=True,
            capture_output=True,
        )
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(certificate, key)
        arrived = []

        class Secure(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.rfile.read(int(self.headers.get("Content-Length", 0)))
                arrived.append((self.command, dict(self.headers)))
                status, _, target = self.path[1:].partition("?")
                if target == "slow":
                    time.sleep(0.6)
                    target = self.path
                self.send_response(int(status))
                if target:
                    self.send_header("Location", target)
                self.send_header("Content-Length", "0")
                self.end_headers()

            do_POST = do_GET

            def log_message(self, *_):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Secure)
        server.socket = context.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        port = server.server_port

        def call(path, headers="MAP {'X-Api-Key': 'k', 'Accept': 'a/b'}", timeout_ms=5000):
            arrived.clear()
            out, problem = shell.run(
                f"LOAD '{httpfs}'; SET GLOBAL ca_cert_file = '{certificate}'; SELECT status, error FROM "
                f"quackapi_fetch('POST', 'https://127.0.0.1:{port}/{path}', 'x', {headers}, timeout_ms := {timeout_ms});"
            )
            check(not problem, problem)
            return json.loads(out)[0]

        for path, method, with_key in [
            ("307?/200", "POST", True),
            ("302?/200", "GET", True),
            (f"307?https://localhost:{port}/200", "POST", False),
        ]:
            answer = call(path)
            check(answer["status"] == 200 and len(arrived) == 2, (path, answer, arrived))
            command, headers = arrived[1]
            check(command == method and headers["Accept"] == "a/b", (path, arrived))
            check(("X-Api-Key" in headers) == with_key, (path, arrived))
        started = time.monotonic()
        answer = call("307?slow", "MAP {}", 2000)
        check(answer["status"] == 0 and time.monotonic() - started < 6, (answer, arrived))
        answer = call("307?file:///etc/passwd")
        check(answer["status"] == 307 and len(arrived) == 1, (answer, arrived))
        answer = call("200", "MAP {'X': 'a' || chr(13) || chr(10) || 'Y: 1'}")
        check(answer["error"].startswith("Invalid") and not arrived, (answer, arrived))
        server.shutdown()


def raw(path, headers="Connection: close\r\n", limit=8):
    """What comes on one connection until it ends or an error answer is there."""
    with socket.create_connection(("127.0.0.1", PORT), timeout=limit) as connection:
        connection.sendall(f"GET {path} HTTP/1.1\r\nHost: a.example\r\n{headers}\r\n".encode())
        data = b""
        while part := connection.recv(65536):
            data += part
            if data.startswith(b"HTTP/1.1 5"):
                break
        return data


def plain():
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=5)
    connection.request("GET", "/plain")
    return connection.getresponse().read() == b'[{"ok":1}]'


def check_mount():
    # A client, or a proxy before us, would take the rest of the connection for something else.
    check(raw("/m/switched").startswith(b"HTTP/1.1 502 "), "101 without an upgrade")
    early = raw("/m/early")
    check(early.startswith(b"HTTP/1.1 200 ") and early.endswith(b"\r\n\r\nfinal"), early)
    check(raw("/m/continue").startswith(b"HTTP/1.1 502 "), "100 without end")
    started = time.monotonic()
    check(raw("/m/drip").startswith(b"HTTP/1.1 504 "), "a head in drops")
    check(time.monotonic() - started < 4, "a head in drops holds the worker")
    session = raw("/m/ws", UPGRADE)
    check(session.startswith(b"HTTP/1.1 101 ") and session.endswith(b"hello"), session)
    check(raw("/m/drip", UPGRADE + "Origin: http://a.example\r\n", 6).startswith(b"HTTP/1.1 504 "), "a slow upgrade")
    check(plain(), "plain route")


def memory(process):
    with open(f"/proc/{process.pid}/status", encoding="utf-8") as status:
        return int(re.search(r"VmRSS:\s+(\d+)", status.read()).group(1)) // 1024


def check_streams(process):
    # The other host of a redirect is let go with the client.
    left.clear()
    connection = socket.create_connection(("127.0.0.1", PORT))
    connection.sendall(b"GET /follow HTTP/1.1\r\nHost: a.example\r\n\r\n")
    time.sleep(1)
    connection.close()
    for _ in range(50):
        if left:
            break
        time.sleep(0.1)
    check(left == [ELSEWHERE], "the request goes on after the client left")

    # A client that reads nothing stops the other side too, however little text its events have.
    if sys.platform != "linux":
        return
    for path in ("/names", "/lines"):
        before = memory(process)
        connection = socket.create_connection(("127.0.0.1", PORT))
        connection.sendall(b"GET %s HTTP/1.1\r\nHost: a.example\r\n\r\n" % path.encode())
        time.sleep(3)
        grown = memory(process) - before
        connection.close()
        check(grown < 200, f"{path}: {grown} MB for a client that does not read")
    check(plain(), "plain route")


SETUP = f"""
CREATE MOUNT m AT '/m' TO 'http://127.0.0.1:{HOSTILE}';
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS ok;
CREATE ROUTE follow GET '/follow' FORMAT sse AS
  FROM quackapi_fetch_lines('GET', '{BUSY}/moved?http://127.0.0.1:{ELSEWHERE}/silent', timeout_ms := 60000);
CREATE ROUTE names GET '/names' FORMAT sse AS
  SELECT repeat('x', 100000) AS text, event FROM quackapi_fetch_events('GET', '{BUSY}/names');
CREATE ROUTE lines GET '/lines' FORMAT sse AS
  SELECT repeat('x', 1000) AS text, line FROM quackapi_fetch_lines('GET', '{BUSY}/lines');
FROM quackapi_serve({PORT}, block := true, access_log := false, cancel_on_disconnect := true,
  query_timeout_ms := 2000);
"""


def main():
    binary, extension = (os.path.abspath(path) for path in sys.argv[1:3])
    for name in [name for name in os.environ if name.lower().endswith("_proxy")]:
        del os.environ[name]
    serve(HOSTILE)
    serve(ELSEWHERE)
    shell = Shell(binary, extension)
    check_calls(shell)
    check_https(shell)
    process = subprocess.Popen(shell.command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)
    try:
        process.stdin.write(shell.load + SETUP)
        process.stdin.close()
        for _ in range(100):
            try:
                if plain():
                    break
            except OSError:
                time.sleep(0.1)
        check_mount()
        check_streams(process)
    finally:
        process.kill()
        process.wait()
    print("hostile upstream: ok")


if __name__ == "__main__":
    main()
