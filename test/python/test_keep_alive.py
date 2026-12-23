"""Check that open connections do not hold workers and that keep-alive behaves.

Usage: python test/python/test_keep_alive.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

PORT = 29361


def wait_for_server(process, port):
    deadline = time.monotonic() + 20
    while True:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            if process.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError("Server did not become ready")
            time.sleep(0.05)


class Client:
    def __init__(self):
        self.socket = socket.create_connection(("127.0.0.1", PORT), timeout=10)
        self.buffer = b""

    def send(self, path, method="GET", body=b"", headers=""):
        self.socket.sendall(self.encode(path, method, body, headers))

    @staticmethod
    def encode(path, method="GET", body=b"", headers=""):
        length = f"Content-Length: {len(body)}\r\n" if body else ""
        return f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n{headers}{length}\r\n".encode() + body

    def read(self):
        while b"\r\n\r\n" not in self.buffer:
            self.fill()
        head, self.buffer = self.buffer.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        headers = dict(line.lower().split(": ", 1) for line in lines[1:])
        length = int(headers.get("content-length", 0))
        while len(self.buffer) < length:
            self.fill()
        body, self.buffer = self.buffer[:length], self.buffer[length:]
        return int(lines[0].split()[1]), headers, body

    def fill(self):
        data = self.socket.recv(65536)
        if not data:
            raise EOFError("connection closed")
        self.buffer += data

    def get(self, path):
        self.send(path)
        return self.read()

    def closed(self):
        """True once the server has closed this connection."""
        try:
            return self.socket.recv(1) == b""
        except ConnectionResetError:
            return True


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def test_idle_connections_do_not_hold_workers():
    silent = [Client() for _ in range(6)]
    idle = [Client() for _ in range(6)]
    for client in idle:
        check(client.get("/hello")[0] == 200, "first request on each connection")
    started = time.monotonic()
    for client in idle + silent:
        check(client.get("/hello")[0] == 200, "request on an idle connection")
    elapsed = time.monotonic() - started
    check(elapsed < 1.5, f"12 connections waited for 2 workers: {elapsed:.2f}s")


def test_pipelined_requests():
    client = Client()
    client.socket.sendall(b"".join(Client.encode(f"/item/{i}") for i in range(20)))
    answers = [client.read()[2] for _ in range(20)]
    check(answers == [b'[{"id":%d}]' % i for i in range(20)], f"pipelined answers: {answers}")


def test_errors_keep_the_connection():
    client = Client()
    for path, status in (("/missing", 404), ("/item/abc", 422), ("/hello", 200)):
        answer = client.get(path)
        check(answer[0] == status, f"{path}: {answer}")
        check(answer[1].get("connection") != "close", f"{path} closed the connection")
    # The unread body of an unrouted request must not become the next request.
    client.send("/missing", "POST", Client.encode("/item/1"))
    check(client.read()[0] == 404, "POST to a missing route")
    check(client.get("/item/2")[2] == b'[{"id":2}]', "request after a rejected body")


def test_slow_requests_do_not_hold_workers():
    # More half-sent requests than workers: each used to hold a worker until its client finished.
    stalled = [Client() for _ in range(6)]
    for client in stalled:
        client.socket.sendall(b"GET /hello HTTP/1.1\r\nHost: localhost\r\n")
    time.sleep(0.2)
    started = time.monotonic()
    check(Client().get("/hello")[0] == 200, "request beside half-sent requests")
    elapsed = time.monotonic() - started
    check(elapsed < 1, f"a request waited {elapsed:.2f}s behind half-sent requests")
    # A request that arrives in pieces is still answered.
    pieces = stalled[0]
    pieces.socket.sendall(b"X-Late: 1\r\n")
    time.sleep(0.2)
    pieces.socket.sendall(b"\r\n")
    check(pieces.read()[2] == b'[{"msg":"world"}]', "request sent in three pieces")
    whole = Client.encode("/missing", "POST", b"x" * 300)
    pieces.socket.sendall(whole[:-200])
    time.sleep(0.2)
    pieces.socket.sendall(whole[-200:])
    check(pieces.read()[0] == 404, "body sent in two pieces")
    check(pieces.get("/item/7")[2] == b'[{"id":7}]', "request after a body sent in pieces")
    # One that never finishes is closed once the idle timeout passes.
    started = time.monotonic()
    check(stalled[1].closed(), "half-sent request was served")
    elapsed = time.monotonic() - started
    check(elapsed < 6, f"half-sent request stayed open for {elapsed:.1f}s, expected about 2")


def test_truncated_request_ends_at_once():
    # The poller reported such a client again and again, so a worker spun until the idle timeout.
    for request in (b"GET /hello HTTP/1.1\r\nHost: loc", Client.encode("/hello") + b"GET /he"):
        client = Client()
        started = time.monotonic()
        client.socket.sendall(request)
        client.socket.shutdown(socket.SHUT_WR)
        while client.socket.recv(65536):
            pass
        elapsed = time.monotonic() - started
        check(elapsed < 1, f"a truncated request stayed open for {elapsed:.1f}s")


def test_unparsable_request_closes():
    for request in (b"NONSENSE\r\n\r\n", b"GET / HTTP/1.1\r\nbad header\r\n\r\n"):
        client = Client()
        client.socket.sendall(request + Client.encode("/hello"))
        check(client.read()[0] == 400, "unparsable request")
        try:
            check(client.buffer == b"" and client.closed(), "data after an unparsable request was served")
        except EOFError:
            pass


def test_max_count_and_idle_timeout():
    client = Client()
    last = [client.get("/hello")[1].get("connection") for _ in range(50)][-1]
    check(last == "close" and client.closed(), "keep_alive_max_count := 50")
    client = Client()
    client.get("/hello")
    started = time.monotonic()
    check(client.closed(), "keep_alive_timeout_sec")
    elapsed = time.monotonic() - started
    check(1.5 < elapsed < 6, f"idle connection closed after {elapsed:.1f}s, expected about 2")


def test_admission_limit():
    clients = [Client() for _ in range(2 + 20)]
    for client in clients:
        check(client.get("/hello")[0] == 200, "connection within the limit")
    check(Client().closed(), "connection past worker_threads + max_pending_requests")


def test_stop_answers_running_requests(process):
    client = Client()
    client.send("/slow")
    time.sleep(0.3)
    idle = Client()
    answers = []
    reader = threading.Thread(target=lambda: answers.append(client.read()))
    reader.start()
    process.stdin.write(f"SELECT * FROM quackapi_stop({PORT});\n")
    process.stdin.flush()
    reader.join(15)
    check(answers and answers[0][0] == 200, f"request running at stop: {answers}")
    check(idle.closed(), "idle connection after stop")
    process.stdin.write(".exit\n")
    process.stdin.flush()
    check(process.wait(timeout=15) == 0, "exit code")


def main():
    if len(sys.argv) != 3:
        raise SystemExit("Usage: test_keep_alive.py DUCKDB_BINARY QUACKAPI_EXTENSION")
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    process = subprocess.Popen(
        [sys.argv[1], "-unsigned", "-init", "/dev/null", ":memory:"], stdin=subprocess.PIPE, text=True
    )
    try:
        process.stdin.write(
            f"""LOAD '{extension}';
CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item GET '/item/:id' AS SELECT $id::INTEGER AS id;
CREATE ROUTE slow GET '/slow' AS SELECT count(*) AS n FROM range(1000000000) t(i) WHERE i % 7 = 3;
SELECT * FROM quackapi_serve({PORT}, host := '127.0.0.1', access_log := false, worker_threads := 2,
	max_pending_requests := 20, keep_alive_max_count := 50, keep_alive_timeout_sec := 2);
"""
        )
        process.stdin.flush()
        wait_for_server(process, PORT)
        for test in (
            test_idle_connections_do_not_hold_workers,
            test_pipelined_requests,
            test_errors_keep_the_connection,
            test_slow_requests_do_not_hold_workers,
            test_truncated_request_ends_at_once,
            test_unparsable_request_closes,
            test_max_count_and_idle_timeout,
        ):
            test()
            print("ok", test.__name__, flush=True)
        time.sleep(4)  # let the connections above expire
        test_admission_limit()
        print("ok test_admission_limit", flush=True)
        time.sleep(4)
        test_stop_answers_running_requests(process)
        print("ok test_stop_answers_running_requests", flush=True)
    finally:
        process.kill()
        process.wait()


if __name__ == "__main__":
    main()
