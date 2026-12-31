"""What a server that runs for months must survive: clients that hang or vanish, callers that wait for a dead address,
no more file descriptors, definitions that change under an open stream, and being stopped in the middle of things.

Usage: python test/python/test_reliability.py DUCKDB_BINARY QUACKAPI_EXTENSION [TEST...]
"""

import base64
import contextlib
import hashlib
import hmac
import http.client
import json
import os
import resource
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from test_background_jobs import SLOW, App, free_port


def until(condition, what, seconds=15):
    deadline = time.monotonic() + seconds
    while not (value := condition()):
        assert time.monotonic() < deadline, what
        time.sleep(0.05)
    return value


def raw(port, data=b"", timeout=15):
    client = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    client.sendall(data)
    return client


def read_until(client, wanted, seconds=15):
    client.settimeout(seconds)
    got = b""
    while wanted not in got:
        piece = client.recv(65536)
        assert piece, f"closed after {got[-300:]!r}"
        got += piece
    return got


def ended(client, seconds):
    """Whether the server ends the answer or the connection in time, whatever it still sends."""
    client.settimeout(seconds)
    deadline = time.monotonic() + seconds
    got = b""
    try:
        while time.monotonic() < deadline:
            piece = client.recv(65536)
            got = (got + piece)[-5:]
            if not piece or got == b"0\r\n\r\n":
                return True
    except TimeoutError:
        pass
    except ConnectionError:
        return True
    return False


def open_events(port, path="/events", headers=""):
    client = raw(port, f"GET {path} HTTP/1.1\r\nHost: x\r\n{headers}\r\n".encode())
    assert b" 200 " in read_until(client, b"\r\n\r\n")
    return client


def open_websocket(port, path):
    client = raw(
        port,
        f"GET {path} HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        f"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {base64.b64encode(b'0' * 16).decode()}\r\n\r\n".encode(),
    )
    assert b" 101 " in read_until(client, b"\r\n\r\n")
    return client


def say(client, word):
    client.sendall(bytes([0x81, 0x80 | len(word), 0, 0, 0, 0]) + word)


class DeadAddress:
    """An address where connecting neither succeeds nor fails, as behind a firewall that drops everything."""

    def __enter__(self):
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(0)
        self.port = self.listener.getsockname()[1]
        self.waiting = []
        for _ in range(4):
            client = socket.socket()
            client.setblocking(False)
            client.connect_ex(("127.0.0.1", self.port))
            self.waiting.append(client)
        time.sleep(0.1)
        return self

    def __exit__(self, *_):
        for client in (*self.waiting, self.listener):
            client.close()


def test_dead_address(start):
    """A request that is cancelled while it connects to a dead address holds nobody else up."""
    with DeadAddress() as dead:
        app = start(
            f"""
CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;
CREATE ROUTE dead GET '/dead' AS
  SELECT * FROM quackapi_get('http://127.0.0.1:{dead.port}/');
CREATE ROUTE endless GET '/endless' WITH (timeout='1s') AS SELECT {SLOW.format(n=1000000)} AS n;
"""
        )
        with ThreadPoolExecutor(8) as pool:
            waiting = [pool.submit(app.request, "GET", "/dead") for _ in range(4)]
            time.sleep(0.5)
            app.sql("SELECT quackapi_cancel_request(request_id) FROM quackapi_active_requests();")
            slowest = 0
            end = time.monotonic() + 3
            while time.monotonic() < end:
                started = time.monotonic()
                assert app.request("GET", "/quick").status == 200
                slowest = max(slowest, time.monotonic() - started)
            assert slowest < 1, f"a quick request took {slowest:.1f} s"
            started = time.monotonic()
            assert app.request("GET", "/endless").status in (503, 504)
            assert time.monotonic() - started < 3, "the time limit came late"
            assert [answer.result().status for answer in waiting] == [503] * 4
        app.close()


def test_slow_uploads(start):
    """Clients that send their body slowly do not use up the threads that answer everyone else."""
    app = start(
        "CREATE ROUTE put POST '/put' BODY BLOB AS SELECT octet_length($body) AS n, sleep_ms(200) IS NULL AS slept;"
        "CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;",
        ", worker_threads := 2",
    )
    head = b"POST /put HTTP/1.1\r\nHost: x\r\nContent-Type: application/octet-stream\r\nContent-Length: 1000\r\n\r\n"
    clients = [raw(app.port, head + b"x" * 10) for _ in range(20)]
    time.sleep(0.5)
    for _ in range(10):
        started = time.monotonic()
        assert app.request("GET", "/quick").status == 200
        assert time.monotonic() - started < 1.5
    started = time.monotonic()
    for client in clients:
        client.sendall(b"x" * 990)
    for client in clients:
        assert b'"n":1000' in read_until(client, b"}]")
        client.close()
    # Two workers are two workers, however many bodies arrive at once.
    assert time.monotonic() - started > 1.9, "more requests than workers ran at the same time"
    app.close()


def test_no_file_descriptors(start):
    """With no descriptor left the server refuses what it must, and goes on as soon as there are some again."""
    app = start("CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;")
    assert app.request("GET", "/quick").status == 200
    used = len(os.listdir(f"/proc/{app.process.pid}/fd"))
    limits = resource.prlimit(app.process.pid, resource.RLIMIT_NOFILE)
    resource.prlimit(app.process.pid, resource.RLIMIT_NOFILE, (used + 5, limits[1]))
    clients = [raw(app.port) for _ in range(60)]
    time.sleep(1)
    for client in clients:
        client.close()
    resource.prlimit(app.process.pid, resource.RLIMIT_NOFILE, limits)

    def answers():
        try:
            return app.request("GET", "/quick").status == 200
        except OSError:
            return False

    until(answers, "the server stopped taking connections")
    app.close()


def test_uncacheable_answers(start):
    """Requests that waited for an answer which cannot be kept run side by side, not one after the other."""
    app = start(
        "CREATE ROUTE sleepy GET '/sleepy' CACHE TTL '30s' AS SELECT sleep_ms(500) IS NULL AS done, 503 AS response_status;"
    )
    with ThreadPoolExecutor(12) as pool:
        started = time.monotonic()
        answers = list(pool.map(lambda _: app.request("GET", "/sleepy").status, range(12)))
        took = time.monotonic() - started
    assert answers == [503] * 12, answers
    assert took < 4, f"12 requests of half a second took {took:.1f} s"
    app.close()


class Collector(BaseHTTPRequestHandler):
    """Takes traces, but needs a while."""

    def do_POST(self):
        self.rfile.read(int(self.headers["Content-Length"]))
        time.sleep(0.2)
        self.send_response(200)
        self.end_headers()

    def log_message(self, *_):
        pass


def test_flush_under_load(start):
    """quackapi_telemetry_flush waits for what is there, not until nobody asks anything any more."""
    collector = ThreadingHTTPServer(("127.0.0.1", 0), Collector)
    threading.Thread(target=collector.serve_forever, daemon=True).start()
    app = start("CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;")
    port = free_port()
    app.run(
        f"FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', otlp_endpoint := 'http://127.0.0.1:{collector.server_port}');"
    )
    done = threading.Event()

    def ask():
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
        while not done.is_set():
            connection.request("GET", "/quick")
            connection.getresponse().read()
        connection.close()

    threads = [threading.Thread(target=ask) for _ in range(8)]
    for thread in threads:
        thread.start()
    time.sleep(0.5)
    timer = threading.Timer(12, done.set)
    timer.start()
    try:
        started = time.monotonic()
        app.sql(f"FROM quackapi_telemetry_flush({port});")
        assert time.monotonic() - started < 8
    finally:
        timer.cancel()
        done.set()
        for thread in threads:
            thread.join()
    app.close()


def test_stop_ends_streams(start):
    """A stop interrupts the query of a stream when the time to drain is over."""
    for path, setup in (
        (
            "/rows",
            f"CREATE ROUTE rows GET '/rows' FORMAT csv WITH (stream := true) AS SELECT i, {SLOW.format(n=1000000)} AS n FROM range(9) t(i);",
        ),
        (
            "/events",
            f"CREATE STREAM events GET '/events' WITH (interval='100ms') AS SELECT {SLOW.format(n=1000000)} AS n;",
        ),
    ):
        app = start(setup, ", drain_timeout_sec := 1")
        with raw(app.port, f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode()):
            time.sleep(1)
            started = time.monotonic()
            app.close()
            assert time.monotonic() - started < 10, f"{path} held the stop up"


def drip(clients, piece=b" ", every=0.5):
    """Sends a byte on each connection now and then, so that none of them is ever silent. Returns what ends that."""
    done = threading.Event()

    def send():
        while not done.wait(every):
            for client in clients:
                with contextlib.suppress(OSError):
                    client.sendall(piece)

    threading.Thread(target=send, daemon=True).start()
    return done


def test_dripping_bodies(start):
    """Clients that send a body one byte at a time cannot hold every thread for as long as they like."""
    app = start(
        "CREATE ROUTE put POST '/put' BODY BLOB AS SELECT octet_length($body) AS n;"
        "CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;",
        ", worker_threads := 2, max_streams := 4, read_timeout_sec := 2",
    )
    head = b"POST /put HTTP/1.1\r\nHost: x\r\nContent-Type: application/octet-stream\r\n"
    sized = [raw(app.port, head + b"Content-Length: 100000\r\n\r\n") for _ in range(6)]
    # The extension of a chunk's size line is no part of the body, and counts all the same.
    chunked = [raw(app.port, head + b"Transfer-Encoding: chunked\r\n\r\n1;") for _ in range(6)]
    done = drip(sized + chunked)
    with raw(app.port, b"GET /quick HTTP/1.1\r\nHost: x\r\n\r\n") as client:
        assert b'"n":1' in read_until(client, b"}]", 15)
    done.set()
    # Slow, but not that slow: 8 KB in 4 seconds.
    with raw(app.port, head + b"Content-Length: 8000\r\n\r\n") as client:
        for _ in range(8):
            client.sendall(b"x" * 1000)
            time.sleep(0.5)
        assert b'"n":8000' in read_until(client, b"}]")
    app.close()


def test_stop_ends_dripping_clients(start):
    """A client that goes on sending a byte at a time does not hold a stop up."""
    setup = (
        "CREATE ROUTE put POST '/put' BODY BLOB AS SELECT octet_length($body) AS n;"
        f"CREATE ROUTE slow GET '/slow' AS SELECT {SLOW.format(n=20000)} AS n;"
        "CREATE STREAM echo WS '/echo' AS SELECT $message AS said;"
    )
    for options, seconds in ((", drain_timeout_sec := 1", 6), (", read_timeout_sec := 2", 12)):
        app = start(setup, options)
        body = raw(
            app.port,
            b"POST /put HTTP/1.1\r\nHost: x\r\nContent-Type: application/octet-stream\r\nContent-Length: 100000\r\n\r\n",
        )
        frame = open_websocket(app.port, "/echo")
        frame.sendall(b"\x81\xfe\xff\xff\0\0\0\0")
        done = drip([body, frame], b"x" * 500)
        # So that the test fails rather than hangs.
        threading.Timer(30, done.set).start()
        time.sleep(1)
        started = time.monotonic()
        app.close()
        assert time.monotonic() - started < seconds, f"the stop took {time.monotonic() - started:.1f} s"
        done.set()


def test_secret_changed_while_opening(start):
    """A stream that is still being opened when its auth scheme changes ends like one that was open."""
    app = start(
        f"""
CREATE AUTH people AS JWT (SECRET 'a-secret-of-at-least-32-random-bytes');
CREATE STREAM events GET '/events' REQUIRE people WITH (interval='100ms') AS SELECT 1 AS n;
CREATE STREAM echo WS '/echo' REQUIRE people AS SELECT $message AS said;
CREATE MIDDLEWARE wait BEFORE AS SELECT {SLOW.format(n=300)} IS NOT NULL AS allow;
"""
    )
    bearer = token({"sub": "ann"}, "a-secret-of-at-least-32-random-bytes")
    head = f"Host: x\r\nAuthorization: Bearer {bearer}\r\n"
    upgrade = (
        "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
        f"Sec-WebSocket-Key: {base64.b64encode(b'0' * 16).decode()}\r\n"
    )
    events = raw(app.port, f"GET /events HTTP/1.1\r\n{head}\r\n".encode())
    echo = raw(app.port, f"GET /echo HTTP/1.1\r\n{head}{upgrade}\r\n".encode())
    time.sleep(0.2)
    assert app.sql("SELECT count(*) AS n FROM quackapi_active_requests();")[0]["n"] == 2, "opened too soon"
    app.sql("CREATE OR REPLACE AUTH people AS JWT (SECRET 'another-secret-of-at-least-32-bytes');")
    assert b" 200 " in read_until(events, b"\r\n\r\n", 60)
    # In one go: the close can arrive together with the header.
    assert b" 101 " in read_until(echo, b"\x03\xf4", 60)
    assert ended(events, 5), "the event stream goes on with the old secret"
    app.close()


def test_cancel_stream(start):
    """quackapi_cancel_request reaches the query of a stream while that query computes."""
    app = start(
        "CREATE STREAM events GET '/events' WITH (interval='100ms') AS "
        "SELECT 1 AS id, sum(sin(i)) AS n FROM range(if($last_id::BIGINT IS NULL, 1, 100000000000)) t(i);"
        "CREATE STREAM echo WS '/echo' AS "
        f"SELECT CASE WHEN $message = 'slow' THEN {SLOW.format(n=1000000)} ELSE 0 END AS n;"
    )
    events, echo = open_events(app.port), open_websocket(app.port, "/echo")
    say(echo, b"slow")
    time.sleep(1)
    app.sql("SELECT quackapi_cancel_request(request_id) FROM quackapi_active_requests();")
    assert ended(events, 5), "a cancelled stream goes on"
    read_until(echo, b"\x88", 5)
    echo.close()
    app.close()


def test_streams_follow_definitions(start):
    """An open stream ends when it is replaced or dropped, or when a policy on its table changes."""
    app = start(
        """
CREATE TABLE notes AS SELECT 'ann' AS owner, 'x' AS note;
CREATE STREAM events GET '/events' WITH (interval='100ms') AS SELECT note FROM notes;
CREATE STREAM other GET '/other' WITH (interval='100ms') AS SELECT 1 AS n;
CREATE STREAM echo WS '/echo' AS SELECT upper($message) AS said;
CREATE AUTH people AS JWT (SECRET 'a-secret-of-at-least-32-random-bytes');
CREATE STREAM secret GET '/secret' REQUIRE people WITH (interval='100ms') AS SELECT 1 AS n;
CREATE ROW ACCESS POLICY nobody AS (owner VARCHAR) RETURNS BOOLEAN USING (false);
"""
    )
    events, other, echo = open_events(app.port), open_events(app.port, "/other"), open_websocket(app.port, "/echo")
    say(echo, b"hi")
    assert b"HI" in read_until(echo, b"}")
    app.sql("ALTER TABLE notes ADD ROW ACCESS POLICY nobody ON (owner);")
    assert ended(events, 5), "the stream goes on past the new policy"
    app.sql("CREATE OR REPLACE STREAM echo WS '/echo' AS SELECT lower($message) AS said;")
    say(echo, b"Hi")
    assert b"\x03\xf4" in read_until(echo, b"\x03\xf4")
    with open_websocket(app.port, "/echo") as again:
        say(again, b"Hi")
        assert b'"hi"' in read_until(again, b"}")
        # Also without another message.
        app.sql("DROP STREAM echo;")
        read_until(again, b"\x03\xf4", 5)
    bearer = token({"sub": "ann"}, "a-secret-of-at-least-32-random-bytes")
    secret = open_events(app.port, "/secret", f"Authorization: Bearer {bearer}\r\n")
    app.sql("CREATE OR REPLACE AUTH people AS JWT (SECRET 'another-secret-of-at-least-32-bytes');")
    assert ended(secret, 5), "the stream goes on after its secret was changed"
    assert not ended(other, 0.5), "a change to another stream ended this one"
    echo.close()
    app.sql("DROP STREAM other;")
    assert ended(other, 5), "the dropped stream goes on"
    app.close()


def test_silent_stream(start):
    """A stream without events says something every 15 seconds, and a client that hangs is not kept for good."""
    app = start(
        "CREATE STREAM events GET '/events' WITH (interval='100ms') AS SELECT 1 AS n WHERE false;"
        "CREATE STREAM rare GET '/rare' WITH (interval='60s') AS SELECT 1 AS n;"
    )
    with open_events(app.port) as client, open_events(app.port, "/rare") as rare:
        read_until(client, b":\n\n", 25)
        read_until(rare, b":\n\n", 5)
    app.close()


def test_websocket_pieces(start):
    """Frames that arrive byte by byte, and answers longer than what a slow reader has room for."""
    app = start("CREATE STREAM echo WS '/echo' AS SELECT $message AS said, repeat('x', 8000000) AS padding;")
    with open_websocket(app.port, "/echo") as client:
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        word = b"a" * 130
        for byte in bytes([0x81, 0xFE, 0, 130, 0, 0, 0, 0]):
            client.sendall(bytes([byte]))
            time.sleep(0.02)
        client.sendall(word)
        # Long enough for the server to fill the connection's buffers.
        time.sleep(1)
        say(client, b"second")
        with client.makefile("rb") as answers:
            for said in (word, b"second"):
                first, short = answers.read(2)
                assert (first, short) == (0x81, 127), "the frame before this one was cut off"
                message = answers.read(int.from_bytes(answers.read(8), "big"))
                assert json.loads(message)["said"] == said.decode()
    app.close()


def test_slow_readers(start):
    """What does not fit into a connection's buffer at once arrives all the same, in both directions."""
    behind = socket.create_server(("127.0.0.1", 0))
    received = []

    def answer_after_a_while():
        client, _ = behind.accept()
        with client:
            # Meanwhile the sender's buffer fills up.
            time.sleep(1)
            head, _, body = read_until(client, b"\r\n\r\n").partition(b"\r\n\r\n")
            while len(body) < 8_000_000 and (piece := client.recv(1 << 20)):
                body += piece
            received.append((head, body))
            client.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")

    threading.Thread(target=answer_after_a_while, daemon=True).start()
    with tempfile.TemporaryDirectory() as folder:
        content = os.urandom(9_000_000)
        Path(folder, "data.bin").write_bytes(content)
        app = start(
            f"CREATE MOUNT behind AT '/behind' TO 'http://127.0.0.1:{behind.getsockname()[1]}';"
            f"CREATE STATIC files '/files' FROM '{folder}';"
        )
        upload = os.urandom(1000) * 8000
        client = http.client.HTTPConnection("127.0.0.1", app.port, timeout=20)
        client.request("POST", "/behind/x", upload, {"X-Long": "y" * 4000})
        response = client.getresponse()
        assert (response.status, response.read()) == (200, b"ok")
        assert b"X-Long: " + b"y" * 4000 in received[0][0] and received[0][1] == upload, "the upload was cut off"

        # Many separators, so that some of them meet a full buffer.
        ranges = [(first, first + 19_900) for first in range(0, 9_000_000, 20_000)]
        wanted = ",".join(f"{first}-{last}" for first, last in ranges)
        request = f"GET /files/data.bin HTTP/1.1\r\nHost: x\r\nRange: bytes={wanted}\r\n\r\n"
        with raw(app.port, request.encode()) as client:
            time.sleep(1)
            head, _, body = read_until(client, b"\r\n\r\n").partition(b"\r\n\r\n")
            length = int(head.lower().split(b"content-length: ")[1].split(b"\r\n")[0])
            while len(body) < length:
                piece = client.recv(20_000)
                assert piece, "the answer is shorter than it said"
                body += piece
            assert b" 206 " in head, head
            for (first, last), part in zip(ranges, body.split(b"Content-Range: ")[1:], strict=True):
                assert part.partition(b"\r\n\r\n")[2].startswith(content[first : last + 1]), first
        app.close()
    behind.close()


def test_body_is_no_request(start):
    """A body that the server does not read ends the connection. It is never taken for the next request."""
    app = start("CREATE ROUTE secret GET '/secret' AS SELECT 'second' AS answer;")
    hidden = "GET /secret HTTP/1.1\r\nHost: x\r\n\r\n"
    upgrade = "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: "
    upgrade += base64.b64encode(b"0" * 16).decode() + "\r\n"
    for headers in (f"Content-Length: {len(hidden)}, {len(hidden)}\r\n", f"{upgrade}Content-Length: {len(hidden)}\r\n"):
        with raw(app.port, f"GET /none HTTP/1.1\r\nHost: x\r\n{headers}\r\n{hidden}".encode()) as client:
            client.settimeout(2)
            got = b""
            try:
                while piece := client.recv(65536):
                    got += piece
            except (TimeoutError, ConnectionError):
                pass
            assert got.startswith(b"HTTP/1.1 4") and got.count(b"HTTP/1.1 ") == 1, got
    app.close()


def test_rate_limit_of_many_clients(start):
    """After very many clients in one window, the next one is still served, and a client is an IPv6 network."""
    app = start(
        "CREATE ROUTE daily GET '/daily' RATE LIMIT 2 PER 86400 AS SELECT 1 AS n;"
        "CREATE ROUTE token GET '/token' RATE LIMIT 2 PER 86400 AS SELECT 1 AS n;",
        ", trusted_proxies := '127.0.0.1'",
    )

    def ask(path, addresses):
        """The statuses, over one connection."""
        requests = "".join(f"GET {path} HTTP/1.1\r\nHost: x\r\nX-Forwarded-For: {one}\r\n\r\n" for one in addresses)
        with raw(app.port) as client, client.makefile("rb") as answers:
            sender = threading.Thread(target=client.sendall, args=(requests.encode(),))
            sender.start()
            statuses = []
            for _ in addresses:
                statuses.append(int(answers.readline().split()[1]))
                length = 0
                while (line := answers.readline().lower()) != b"\r\n":
                    if line.startswith(b"content-length:"):
                        length = int(line.split(b":")[1])
                answers.read(length)
            sender.join()
            return statuses

    assert ask("/token", ["9.9.9.9"] * 3) == [200, 200, 429]
    many = [f"10.{n >> 16}.{n >> 8 & 255}.{n & 255}" for n in range(100_500)]
    parts = [many[at : at + 5000] for at in range(0, len(many), 5000)]
    with ThreadPoolExecutor(8) as pool:
        for statuses in pool.map(lambda part: ask("/daily", part), parts):
            assert set(statuses) == {200}, "a new client was turned away"
    assert ask("/token", ["9.9.9.9"]) == [429], "clients of one route reset the count of another"
    assert ask("/token", ["2001:db8::1", "2001:db8::2", "2001:db8:0:0:9::3", "2001:db8:0:1::1"]) == [200, 200, 429, 200]
    app.close()


def test_delete_that_enqueues(start):
    """A DELETE holds a lock that a checkpoint waits for, and here the statement's own function commits enough for one."""
    with tempfile.TemporaryDirectory() as folder:
        app = start(
            "CREATE QUEUE q; CREATE TABLE outbox AS SELECT i AS id, repeat('x', 20000) AS message FROM range(300) t(i);"
            "CREATE TABLE sent (message VARCHAR); CHECKPOINT; SET checkpoint_threshold = '1MB';"
            "CREATE ROUTE send POST '/send' AS DELETE FROM outbox"
            " WHERE quackapi_enqueue('q', to_json(message)) IS NOT NULL RETURNING id;"
            "CREATE ROUTE run POST '/run' AS DELETE FROM outbox"
            " WHERE quackapi_selfdispatch(format('INSERT INTO sent VALUES (''{}'')', message)).status = 200 RETURNING id;",
            database=Path(folder, "app.db"),
        )
        for path in ("/send", "/run"):
            client = http.client.HTTPConnection("127.0.0.1", app.port, timeout=25)
            client.request("POST", path)
            response = client.getresponse()
            body = response.read()
            assert response.status in (200, 201) and len(json.loads(body)) == 300, body[:300]
            app.sql("INSERT INTO outbox SELECT i, repeat('y', 20000) FROM range(300) t(i);")
        assert app.sql("SELECT count(*)::INT AS n FROM quackapi_jobs;")[0]["n"] == 300
        assert app.sql("SELECT count(*)::INT AS n FROM sent;")[0]["n"] == 300
        app.close()


def test_silent_provider(start):
    """Requests whose tokens can't be checked, because the provider hangs, leave the other routes alone."""
    provider = socket.create_server(("127.0.0.1", 0), backlog=200)
    app = start(
        f"CREATE AUTH people AS JWT (JWKS 'http://127.0.0.1:{provider.getsockname()[1]}/keys', ALGORITHM RS256,"
        " ISSUER 'i', AUDIENCE 'a');"
        "CREATE ROUTE mine GET '/mine' REQUIRE people AS SELECT 1 AS n;"
        "CREATE ROUTE open GET '/open' AS SELECT 1 AS n;",
        ", worker_threads := 4",
    )
    header = {"alg": "RS256", "kid": "a"}
    claims = {"sub": "ann", "iss": "i", "aud": "a", "exp": int(time.time()) + 600}
    parts = (json.dumps(header).encode(), json.dumps(claims).encode(), b"x" * 256)
    bearer = b".".join(base64.urlsafe_b64encode(part).rstrip(b"=") for part in parts).decode()

    def get(path, headers=None):
        client = http.client.HTTPConnection("127.0.0.1", app.port, timeout=60)
        client.request("GET", path, headers=headers or {})
        status = client.getresponse().status
        client.close()
        return status

    # The first one learns that the provider does not answer.
    assert get("/mine", {"Authorization": f"Bearer {bearer}"}) >= 400
    stop = time.monotonic() + 8

    def ask():
        while time.monotonic() < stop:
            get("/mine", {"Authorization": f"Bearer {bearer}"})

    clients = [threading.Thread(target=ask, daemon=True) for _ in range(12)]
    for client in clients:
        client.start()
    slowest = 0
    while time.monotonic() < stop:
        started = time.monotonic()
        assert get("/open") == 200
        slowest = max(slowest, time.monotonic() - started)
        time.sleep(0.05)
    for client in clients:
        client.join()
    assert slowest < 2, f"another route waited {slowest:.1f} s for the identity provider"
    app.close()
    provider.close()


def listening(port):
    try:
        raw(port).close()
        return True
    except OSError:
        return False


def test_signals(start):
    """A stop signal ends a blocking server, and one that comes when no query waits for a server ends the process."""
    port = free_port()
    options = "access_log := false, http_client := 'httplib'"
    app = start("CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;")
    app.process.stdin.write(f"FROM quackapi_serve({port}, {options}, block := true);\n.print 'over'\n")
    app.process.stdin.flush()

    until(lambda: listening(port), "the blocking server did not start")
    app.process.send_signal(signal.SIGTERM)
    while "over" not in app.process.stdout.readline():
        pass
    app.close()

    app = start(
        "CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n; CREATE ROUTE stop POST '/stop' AS FROM quackapi_stop();"
    )
    blocking = free_port()
    app.process.stdin.write(f"FROM quackapi_serve({blocking}, {options}, block := true);\n.print 'over'\n")
    app.process.stdin.flush()
    until(lambda: listening(blocking), "the blocking server did not start")
    connection = http.client.HTTPConnection("127.0.0.1", blocking, timeout=15)
    connection.request("POST", "/stop")
    connection.getresponse().read()
    while "over" not in app.process.stdout.readline():
        pass
    app.process.send_signal(signal.SIGTERM)
    assert app.process.wait(timeout=20) == -signal.SIGTERM, "the signal was swallowed"


def cpu_seconds(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def test_blocking_costs_nothing(start, binary):
    """A server that holds its query open uses no processor while idle and no old transaction holds the log back."""
    with tempfile.TemporaryDirectory() as folder:
        database, port = Path(folder) / "app.db", free_port()
        setup = f"""CREATE TABLE t AS SELECT i, 0 AS n FROM range(100000) r(i);
CREATE ROUTE up POST '/up' AS UPDATE t SET n = n + 1;
CREATE ROUTE keep POST '/checkpoint' AS CHECKPOINT;
CREATE ROUTE stop POST '/stop' AS FROM quackapi_stop();
FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', block := true);"""
        server = subprocess.Popen(
            [binary, "-unsigned", "-no-agent", "-bail", "-csv", str(database), "-c", setup, "-c", "SELECT 'over'"],
            stdout=subprocess.PIPE,
            text=True,
        )

        def post(path):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
            connection.request("POST", path)
            response = connection.getresponse()
            return response.status, response.read()

        until(lambda: listening(port), "the server did not start")
        before = cpu_seconds(server.pid)
        time.sleep(2)
        used = cpu_seconds(server.pid) - before
        assert used < 0.4, f"{used:.2f} s of processor time in 2 idle seconds"
        for _ in range(40):
            assert post("/up")[0] == 200
        log = Path(f"{database}.wal")
        assert log.stat().st_size < 20_000_000, log.stat().st_size
        assert post("/checkpoint")[0] == 200
        assert not log.exists() or log.stat().st_size < 1000
        assert post("/stop")[0] == 200
        assert "over" in server.communicate(timeout=20)[0]

    # DuckDB looks for work without a pause while one of its threads is inside a function.
    waiting = start("")
    waiting.process.stdin.write(f"FROM quackapi_wait({free_port()}, 2500);\n")
    waiting.process.stdin.flush()
    time.sleep(0.3)
    before = cpu_seconds(waiting.process.pid)
    time.sleep(2)
    used = cpu_seconds(waiting.process.pid) - before
    assert used < 0.4, f"{used:.2f} s of processor time in 2 s of quackapi_wait"


def test_full_disk(start, binary):
    """When DuckDB gives the database up, a blocking server ends, so that whatever started it can start it again."""
    with tempfile.TemporaryDirectory() as folder:
        database, port = Path(folder) / "full.db", free_port()
        setup = """SET checkpoint_threshold = '1MB'; CREATE TABLE IF NOT EXISTS notes (id INTEGER, note VARCHAR);
CREATE ROUTE add POST '/add' AS INSERT INTO notes VALUES ($id::INTEGER, $note) RETURNING id;
CREATE ROUTE count GET '/count' AS SELECT count(*) AS n FROM notes;"""
        serve = f"FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', block := {{}});"
        # A write past the limit then fails as on a full disk, and does not end the process.
        server = subprocess.Popen(
            ["sh", "-c", "trap '' XFSZ; exec \"$0\" \"$@\"", binary, "-unsigned", "-no-agent", "-bail", str(database)]
            + ["-c", setup + serve.format("true")],
            stderr=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            text=True,
        )
        until(lambda: listening(port), "the server did not start")
        resource.prlimit(server.pid, resource.RLIMIT_FSIZE, (3_000_000, resource.RLIM_INFINITY))
        confirmed = 0
        statuses = []
        while len(statuses) < 500 and statuses[-3:] != [500] * 3:
            note = base64.b64encode(os.urandom(45_000)).decode()
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
            try:
                connection.request(
                    "POST", "/add", json.dumps({"id": 1, "note": note}), {"Content-Type": "application/json"}
                )
                statuses.append(connection.getresponse().status)
            except OSError:
                break
            finally:
                connection.close()
            confirmed += statuses[-1] == 200
        _, messages = server.communicate(timeout=20)
        assert server.returncode == 1 and "open the database again" in messages, (server.returncode, messages[-2000:])
        app = start(setup, database=database)
        found = app.request("GET", "/count").json()[0]["n"]
        assert confirmed and found in (confirmed, confirmed + 1), (confirmed, found)
        app.close()


def token(claims, secret):
    def encode(data):
        return base64.urlsafe_b64encode(data).rstrip(b"=").decode()

    signed = encode(b'{"alg":"HS256","typ":"JWT"}') + "." + encode(json.dumps(claims).encode())
    return signed + "." + encode(hmac.new(secret.encode(), signed.encode(), hashlib.sha256).digest())


def test_database_goes_away(start):
    """What needs a detached database fails or waits, everything else goes on, and all is well when it is back."""
    secret = "a-secret-of-at-least-32-random-bytes"
    user = {"Authorization": "Bearer " + token({"sub": "ann", "org": "acme"}, secret)}
    with tempfile.TemporaryDirectory() as folder:
        attach = f"ATTACH '{folder}/acme.db' AS tenant_acme;"
        setup = f"""CREATE TABLE IF NOT EXISTS notes (n INTEGER);
CREATE AUTH people AS JWT (SECRET '{secret}', TENANT_CLAIM 'org');
CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n;
CREATE ROUTE count GET '/count' REQUIRE people AS SELECT count(*) AS n FROM notes;
CREATE ROUTE cached GET '/cached' CACHE AS SELECT count(*) AS n FROM tenant_acme.notes;
CREATE ROUTE job POST '/job' REQUIRE people ASYNC AS INSERT INTO notes VALUES (1) RETURNING n;"""
        database = Path(folder) / "main.db"
        create = f"{attach} CREATE TABLE tenant_acme.notes (n INTEGER);"
        app = start(create + setup, ", job_workers := 0", database)
        assert app.request("GET", "/cached").json() == [{"n": 0}]
        assert app.request("POST", "/job", headers=user).status == 202
        app.sql("DETACH tenant_acme;")
        assert app.request("GET", "/count", headers=user).status == 403
        assert app.request("GET", "/cached").status == 500
        assert app.request("GET", "/quick").status == 200
        app.sql(attach)
        assert app.request("GET", "/count", headers=user).json() == [{"n": 0}]
        app.close()

        # A process that works on jobs, but has not attached the tenant's database yet.
        other = "ATTACH ':memory:' AS tenant_other; CREATE TABLE tenant_other.notes (n INTEGER);"
        app = start(other + setup.replace("CREATE ROUTE cached", "-- CREATE ROUTE cached"), database=database)
        time.sleep(1.5)
        query = "SELECT status, attempts FROM quackapi_jobs;"
        assert app.sql(query) == [{"status": "pending", "attempts": 0}], app.sql(query)
        app.sql(attach)
        until(lambda: app.sql(query) == [{"status": "done", "attempts": 1}], "the job did not run")
        assert app.request("GET", "/count", headers=user).json() == [{"n": 1}]
        app.close()


def test_dropped_routes(start):
    """What a server counts for a route goes some time after the route, so that new names don't fill the memory."""
    app = start("CREATE ROUTE stays GET '/stays' AS SELECT 1 AS n;")

    def counted():
        rows = app.sql("SELECT route_name, requests_total FROM quackapi_route_stats() ORDER BY route_name;")
        return {row["route_name"]: row["requests_total"] for row in rows}

    app.request("GET", "/stays")
    for name in ("one", "two", "again"):
        app.sql(f"CREATE ROUTE {name} GET '/{name}' AS SELECT 1 AS n;")
        assert app.request("GET", f"/{name}").status == 200
        app.sql(f"DROP ROUTE {name};")
    app.sql("CREATE ROUTE again GET '/again' AS SELECT 2 AS n;")
    assert counted() == {"stays": 1, "one": 1, "two": 1, "again": 1}, "a monitor could not see their last requests"
    time.sleep(71)
    app.sql("CREATE ROUTE other GET '/other' AS SELECT 1 AS n;")
    assert counted() == {"stays": 1, "again": 1}, counted()
    app.close()


def test_start_and_stop(start):
    """Starting and stopping leaves nothing behind."""
    app = start(
        "CREATE ROUTE quick GET '/quick' AS SELECT 1 AS n; CREATE ROUTE job POST '/job' ASYNC AS SELECT 1 AS n;"
    )

    def size():
        status = Path(f"/proc/{app.process.pid}/status").read_text()
        threads = int(status.split("Threads:")[1].split()[0])
        return len(os.listdir(f"/proc/{app.process.pid}/fd")), threads

    port = free_port()
    before = None
    for number in range(60):
        app.serve(port)
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
        connection.request("GET", "/quick")
        assert connection.getresponse().read() == b'[{"n":1}]'
        app.sql(f"FROM quackapi_stop({port});")
        connection.close()
        if number == 9:
            before = size()
    until(lambda: all(now <= then for now, then in zip(size(), before)) or None, f"{before} grew to {size()}", 10)
    app.close()


def test_descriptions_are_kept(start):
    """Anyone may ask for the API description, and making it plans every handler: not once for each who asks."""
    routes = "".join(
        f"CREATE ROUTE r{i} GET '/r{i}/:id' MCP TOOL 'r{i}' AS SELECT a.id, count(*) AS n FROM t a JOIN t b USING (id) "
        "WHERE a.id = $id::INTEGER GROUP BY ALL;"
        for i in range(200)
    )
    app = start("CREATE TABLE t (id INTEGER);" + routes)
    port = free_port()
    app.serve(port)
    tools = '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
    for method, path, body in (("GET", "/openapi.json", None), ("POST", "/mcp", tools)):

        def ask():
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
            began = time.monotonic()
            connection.request(method, path, body, {"Content-Type": "application/json"} if body else {})
            answer = connection.getresponse()
            text = answer.read()
            connection.close()
            assert answer.status == 200 and b"r199" in text, (answer.status, text[:200])
            return time.monotonic() - began

        first = ask()
        again = min(ask() for _ in range(5))
        assert again < first / 4, (path, first, again)
    app.close()


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    failed = 0
    with tempfile.TemporaryDirectory():
        running = []

        def start(setup, options="", database=None):
            running.append(App(binary, extension, database or ":memory:", setup, options))
            return running[-1]

        for name, test in list(globals().items()):
            if not name.startswith("test_") or (sys.argv[3:] and name not in sys.argv[3:]):
                continue
            started = time.monotonic()
            try:
                test(*[start, binary][: test.__code__.co_argcount])
                print("ok", name, f"{time.monotonic() - started:.1f} s", flush=True)
            except Exception:  # noqa: BLE001 - the others are run all the same
                failed += 1
                traceback.print_exc()
                print("FAILED", name, flush=True)
            for app in running:
                if app.process.poll() is None:
                    app.kill()
            running.clear()
    sys.exit(failed > 0)


if __name__ == "__main__":
    main()
