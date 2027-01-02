"""CREATE MOUNT with several targets, against real servers that are killed, hang and come back under load.

Usage: python test/python/test_mount_targets.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import base64
import hashlib
import http.client
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PORT, FIRST, ALONE = 18981, 18982, 18989
WS_KEY = "dGhlIHNhbXBsZSBub25jZQ=="


class Behind(BaseHTTPRequestHandler):
    """One target, a process of its own. It notes every request it gets to act on in a file that all share."""

    protocol_version = "HTTP/1.1"
    name, folder = "", Path()

    def log_message(self, *_):
        pass

    def reply(self, status, body, length=None):
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body) if length is None else length))
        self.end_headers()
        self.wfile.write(body)

    def note(self):
        with open(self.folder / "seen", "a", encoding="utf-8") as seen:
            seen.write(f"{self.command} {self.path} {self.name}\n")

    def answer(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        path = self.path.split("?")[0]
        if path == "/health":
            return self.reply(503 if (self.folder / f"sick-{self.name}").exists() else 204, b"")
        self.note()
        if path == "/break":
            self.close_connection = True
            return None
        if path == "/half":
            # Whoever is asked first breaks off.
            try:
                (self.folder / "half").touch(exist_ok=False)
            except FileExistsError:
                return self.reply(200, b"whole")
            self.reply(200, b"ha", length=5)
            self.close_connection = True
            return None
        if path == "/slow":
            time.sleep(30)
        if path == "/ws":
            return self.echo()
        if path == "/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.close_connection = True
            for number in range(1000):
                self.wfile.write(f"data: {number}\n\n".encode())
                time.sleep(0.05)
            return None
        if path == "/size":
            return self.reply(200, f"{len(body)} {hashlib.sha256(body).hexdigest()}".encode())
        time.sleep(0.003)
        return self.reply(200, self.name.encode())

    def echo(self):
        """Sends every byte back that comes after the handshake, with the mask taken off."""
        if self.headers.get("Upgrade") != "websocket" or "/ws?no" in self.path:
            return self.reply(418, b"not here")
        accept = hashlib.sha1((self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode())
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", base64.b64encode(accept.digest()).decode())
        self.send_header("Sec-WebSocket-Protocol", "echo.v1")
        self.send_header("X-Subject", self.headers.get("X-Auth-Subject", "-"))
        self.end_headers()
        self.wfile.write(frame(b"hello from " + self.name.encode()))
        self.close_connection = True
        while True:
            kind, message = read_frame(self.rfile)
            if kind is None:
                return None
            self.wfile.write(frame(message, kind))
            if kind == 8:
                return None

    do_GET = do_POST = do_HEAD = do_PUT = do_DELETE = answer


def frame(payload, kind=1, mask=False):
    head = bytes([0x80 | kind])
    masked = 0x80 if mask else 0
    if len(payload) < 126:
        head += bytes([masked | len(payload)])
    elif len(payload) < 65536:
        head += bytes([masked | 126]) + struct.pack(">H", len(payload))
    else:
        head += bytes([masked | 127]) + struct.pack(">Q", len(payload))
    # A key of zeros leaves the payload as it is.
    return head + (bytes(4) if mask else b"") + payload


def read_frame(stream):
    head = stream.read(2)
    if len(head) < 2:
        return None, b""
    length = head[1] & 127
    if length == 126:
        length = struct.unpack(">H", stream.read(2))[0]
    elif length == 127:
        length = struct.unpack(">Q", stream.read(8))[0]
    if head[1] & 128:
        stream.read(4)
    return head[0] & 15, stream.read(length)


class Quiet(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 128

    def handle_error(self, *_):
        pass


if sys.argv[1] == "--behind":
    Behind.name, Behind.folder = sys.argv[3], Path(sys.argv[4])
    Quiet(("127.0.0.1", int(sys.argv[2])), Behind).serve_forever()


DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())


def targets(count):
    return ", ".join(f"'http://127.0.0.1:{FIRST + i}'" for i in range(count))


SETUP = f"""
LOAD '{EXTENSION}';
CREATE AUTH login AS API_KEY;
SELECT * FROM quackapi_add_api_key('login', 'k1', 'ada');
CREATE MOUNT plain AT '/plain' TO {targets(3)};
CREATE MOUNT asked AT '/asked' TO {targets(3)} WITH (health = '/health');
CREATE MOUNT private AT '/private' TO {targets(2)} REQUIRE login;
CREATE MOUNT open_to AT '/open_to' TO {targets(1)} CORS 'https://app.example.com';
CREATE MOUNT alone AT '/alone' TO 'http://127.0.0.1:{ALONE}';
CREATE ROUTE targets GET '/targets' AS
  SELECT mount, target[-1:]::INTEGER - {FIRST % 10} AS nr, up, open_requests, requests, failures, last_error
  FROM quackapi_mount_targets();
CREATE ROUTE metrics GET '/metrics' AS SELECT quackapi_metrics_text() AS text;
CREATE ROUTE cancel POST '/cancel/:id' AS SELECT quackapi_cancel_request($id) AS cancelled;
CREATE ROUTE active GET '/active' AS SELECT request_id FROM quackapi_active_requests() WHERE path = '/plain/slow';
"""


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


def ask(method, path, body=None, headers=None, timeout=20):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=timeout)
    try:
        connection.request(method, path, body=body, headers=headers or {})
        response = connection.getresponse()
        return response.status, response.read()
    finally:
        connection.close()


def state(mount):
    return [row for row in json.loads(ask("GET", "/targets")[1]) if row["mount"] == mount]


def wait_for(what, condition, seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if condition():
            return
        time.sleep(0.05)
    check(False, what)


class Fleet:
    def __init__(self, folder):
        self.folder = folder
        self.processes = {}

    def start(self, number, port=None):
        port = port or FIRST + number
        command = [sys.executable, __file__, "--behind", str(port), f"b{number}", str(self.folder)]
        self.processes[number] = subprocess.Popen(command)

        def listens():
            with socket.socket() as probe:
                return probe.connect_ex(("127.0.0.1", port)) == 0

        wait_for(f"target {number} listens", listens)

    def kill(self, number):
        process = self.processes.pop(number)
        process.kill()
        process.wait()

    def signal(self, number, sent):
        os.kill(self.processes[number].pid, sent)

    def stop(self):
        for number in list(self.processes):
            self.kill(number)

    def seen(self, line):
        """The names of the targets that got this request."""
        lines = (self.folder / "seen").read_text(encoding="utf-8").splitlines()
        return [entry.rsplit(" ", 1)[1] for entry in lines if entry.rsplit(" ", 1)[0] == line]


def load(work, threads, until):
    """Calls work(number) from many threads until `until` is set, and returns what the calls returned."""
    results, lock, numbers = [], threading.Lock(), iter(range(10**9))

    def run():
        while not until.is_set():
            with lock:
                number = next(numbers)
            try:
                result = work(number)
            except (OSError, http.client.HTTPException) as error:
                result = repr(error)
            with lock:
                results.append(result)

    workers = [threading.Thread(target=run) for _ in range(threads)]
    for worker in workers:
        worker.start()
    return results, workers


def sharing():
    names = Counter(ask("GET", "/plain/who")[1] for _ in range(30))
    check(set(names.values()) == {10}, f"idle targets take turns: {names}")
    done = threading.Event()
    results, workers = load(lambda _: ask("GET", "/plain/who"), 100, done)
    time.sleep(1.5)
    done.set()
    for worker in workers:
        worker.join()
    names = Counter(body for _, body in results)
    check({status for status, _ in results} == {200}, "100 clients at once")
    check(min(names.values()) > 0.7 * max(names.values()), f"the load is even: {names}")


def restarts(fleet):
    done = threading.Event()

    def work(number):
        if number % 4:
            return "GET", ask("GET", "/plain/who")[0], number
        return "POST", ask("POST", f"/plain/order?{number}", b"x")[0], number

    results, workers = load(work, 16, done)
    for _ in range(4):
        time.sleep(0.5)
        fleet.kill(1)
        time.sleep(0.7)
        fleet.start(1)
        time.sleep(0.5)
    done.set()
    for worker in workers:
        worker.join()
    broken = [result for result in results if isinstance(result, str)]
    check(not broken, f"quackapi answers every request: {broken[:3]}")
    reads = [status for method, status, _ in results if method == "GET"]
    check(len(reads) > 500 and set(reads) == {200}, f"no read fails: {Counter(reads)}")
    orders = Counter((fleet.folder / "seen").read_text(encoding="utf-8").splitlines())
    orders = Counter(entry.rsplit(" ", 1)[0] for entry in orders.elements() if entry.startswith("POST /order?"))
    check(orders and max(orders.values()) == 1, "no order is sent twice")
    statuses = Counter(status for method, status, _ in results if method == "POST")
    check(set(statuses) <= {200, 502}, statuses)
    for method, status, number in results:
        if method == "POST" and status == 200:
            check(orders[f"POST /order?{number}"] == 1, "an order that was answered arrived")
    print(f"  4 restarts under load: {len(reads)} reads, 0 failed; orders: {dict(statuses)}, 0 sent twice")


def left_out(fleet):
    wait_for("all are up", lambda: (ask("GET", "/plain/who"), all(t["up"] for t in state("plain")))[1])
    fleet.kill(1)
    before = state("plain")[1]
    end = time.monotonic() + 2.5
    count = 0
    while time.monotonic() < end:
        check(ask("GET", "/plain/who")[0] == 200, "one target down")
        # Nobody got it, so it goes on whatever the method.
        check(ask("POST", f"/plain/later?{count}", b"x")[0] == 200, "a POST that was refused goes to the next one")
        count += 1
    after = state("plain")[1]
    check(not after["up"] and after["last_error"] == "did not accept a connection", after)
    # At once, after 1 second, and after 2 more.
    tries = after["requests"] - before["requests"]
    check(1 <= tries <= 3 and after["failures"] - before["failures"] == tries, f"{tries} tries in {count} requests")
    text = ask("GET", "/metrics")[1].decode()
    target = f'mount="plain",target="http://127.0.0.1:{FIRST + 1}"'
    for name, value in (
        ("up", 0),
        ("open_requests", 0),
        ("requests_total", after["requests"]),
        ("failures_total", after["failures"]),
    ):
        check(f"quackapi_mount_target_{name}{{{target}}} {value}.0\n" in text, f"{name} in the metrics: {text}")

    fleet.kill(0)
    fleet.kill(2)
    check(ask("GET", "/plain/who")[0] == 502, "all are down")
    fleet.start(2)
    check(ask("GET", "/plain/who") == (200, b"b2"), "with no target up, those that are left out are asked at once")
    fleet.start(0)
    fleet.start(1)


def once(fleet):
    check(ask("POST", "/plain/break", b"x")[0] == 502 and len(fleet.seen("POST /break")) == 1, "a POST is sent once")
    check(ask("PUT", "/plain/break", b"x")[0] == 502 and len(fleet.seen("PUT /break")) == 1, "and a PUT")
    check(ask("DELETE", "/plain/break")[0] == 502 and len(fleet.seen("DELETE /break")) == 1, "and a DELETE")
    check(ask("GET", "/plain/break")[0] == 502, "a request that breaks every target")
    names = fleet.seen("GET /break")
    check(len(names) == 2 and len(set(names)) == 2, f"is not sent to all of them: {names}")
    check(ask("GET", "/plain/half") == (200, b"whole"), "an answer that breaks off is asked for again")
    (fleet.folder / "half").unlink()
    status, body = ask("POST", "/plain/half", b"x")
    check(status == 502 and b"broke off" in body and len(fleet.seen("POST /half")) == 1, body)


def hanging(fleet):
    wait_for("all are healthy", lambda: all(target["up"] for target in state("asked")))
    fleet.signal(1, signal.SIGSTOP)
    wait_for("a target that hangs is found", lambda: not state("asked")[1]["up"])
    check(state("asked")[1]["last_error"] == "did not answer its health path", state("asked")[1])
    started = time.monotonic()
    for _ in range(20):
        check(ask("GET", "/asked/who")[0] == 200, "the others answer")
    check(time.monotonic() - started < 1, "and nobody waits for the one that hangs")
    fleet.signal(1, signal.SIGCONT)
    wait_for("it comes back", lambda: state("asked")[1]["up"])

    (fleet.folder / "sick-b1").touch()
    wait_for("an unhealthy target is left out", lambda: not state("asked")[1]["up"])
    check(state("asked")[1]["last_error"] == "answered its health path with 503", state("asked")[1])
    names = {ask("GET", "/asked/who")[1] for _ in range(12)}
    check(names == {b"b0", b"b2"}, names)
    (fleet.folder / "sick-b1").unlink()
    wait_for("until it is well", lambda: state("asked")[1]["up"])


def open_requests():
    return sum(target["open_requests"] for target in state("plain"))


def leaving():
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    connection.request("GET", "/plain/events")
    response = connection.getresponse()
    check(response.read1().startswith(b"data: 0\n\n") and open_requests() == 1, "an event stream is an open request")
    response.close()
    connection.close()
    wait_for("until its client leaves", lambda: open_requests() == 0)

    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    connection.request("GET", "/plain/slow")
    wait_for("a request waits", lambda: open_requests() == 1)
    connection.close()
    wait_for("nobody waits for an answer without a client", lambda: open_requests() == 0, 2)

    body = os.urandom(6_000_000)
    expected = f"{len(body)} {hashlib.sha256(body).hexdigest()}".encode()
    check(ask("POST", "/plain/size", body) == (200, expected), "a large body arrives whole")

    answers = []
    waiting = threading.Thread(target=lambda: answers.append(ask("GET", "/plain/slow")))
    waiting.start()
    wait_for("a request waits", lambda: open_requests() == 1)
    identifier = json.loads(ask("GET", "/active")[1])[0]["request_id"]
    check(json.loads(ask("POST", f"/cancel/{identifier}")[1]) == [{"cancelled": True}], "quackapi_cancel_request")
    waiting.join(3)
    check(answers and answers[0][0] == 503, answers)


def upgrade(path, headers=""):
    client = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    client.sendall(
        f"GET {path} HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n"
        f"Sec-WebSocket-Key: {WS_KEY}\r\nSec-WebSocket-Version: 13\r\n{headers}\r\n".encode()
    )
    stream = client.makefile("rb")
    status = int(stream.readline().split()[1])
    head = {}
    while (line := stream.readline().strip()) != b"":
        name, value = line.decode().split(": ", 1)
        head[name.lower()] = value
    return client, stream, status, head


def websockets(fleet):
    client, stream, status, head = upgrade("/plain/ws")
    check(status == 101 and head["sec-websocket-accept"] == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", (status, head))
    check(head["sec-websocket-protocol"] == "echo.v1", "the server behind chooses the protocol")
    kind, message = read_frame(stream)
    check(kind == 1 and message.startswith(b"hello from b"), message)
    for payload in (b"one", os.urandom(300), os.urandom(3_000_000)):
        sender = threading.Thread(target=client.sendall, args=(frame(payload, 2, mask=True),))
        sender.start()
        check(read_frame(stream) == (2, payload), f"{len(payload)} bytes come back")
        sender.join()
    check(open_requests() == 1, "a WebSocket is an open request")
    client.sendall(frame(struct.pack(">H", 4321) + b"bye", 8, mask=True))
    check(read_frame(stream) == (8, struct.pack(">H", 4321) + b"bye"), "the close code comes back")
    check(stream.read() == b"", "and the connection ends")
    wait_for("the session is over", lambda: open_requests() == 0)

    client, _, status, _ = upgrade("/plain/ws")
    check(status == 101, status)
    client.shutdown(socket.SHUT_RDWR)
    client.close()
    wait_for("a client that leaves", lambda: open_requests() == 0)

    _, stream, status, _ = upgrade("/plain/ws?no")
    check(status == 418 and stream.read(8) == b"not here", "a refusal of the server behind")
    check(upgrade("/private/ws")[2] == 401, "REQUIRE holds for WebSockets")
    _, _, status, head = upgrade("/private/ws", "X-API-Key: k1\r\nX-Auth-Subject: root\r\n")
    check(status == 101 and head["x-subject"] == "ada", head)
    check(upgrade("/open_to/ws", "Origin: https://evil.example\r\n")[2] == 403, "CORS names who may open one")
    check(upgrade("/open_to/ws", "Origin: https://app.example.com\r\n")[2] == 101, "and they may")
    check(upgrade("/plain/../private/ws")[2] == 404, "no way around a mount")
    check(upgrade("/alone/ws")[2] == 502, "nobody there")

    client, stream, status, _ = upgrade("/plain/ws")
    name = read_frame(stream)[1].decode()[-1]
    fleet.kill(int(name))
    check(stream.read() == b"", "a server that dies ends its sessions")
    for _ in range(3):
        check(upgrade("/plain/ws")[2] == 101, "and new ones go to the others")
    fleet.start(int(name))


def main():
    with tempfile.TemporaryDirectory() as folder, tempfile.TemporaryFile("w+") as output:
        fleet = Fleet(Path(folder))
        for number in range(3):
            fleet.start(number)
        process = subprocess.Popen(
            [DUCKDB, "-unsigned", "-init", "/dev/null", ":memory:"],
            stdin=subprocess.PIPE,
            stdout=output,
            stderr=subprocess.STDOUT,
            text=True,
        )
        process.stdin.write(
            f"{SETUP}FROM quackapi_serve({PORT}, block := false, query_timeout_ms := 5000, access_log := false,\n  cancel_on_disconnect := true);\n"
        )
        process.stdin.flush()

        def ready():
            try:
                return ask("GET", "/health")[0] == 200
            except OSError:
                return False

        try:
            wait_for("quackapi starts", ready)
            sharing()
            once(fleet)
            left_out(fleet)
            restarts(fleet)
            hanging(fleet)
            leaving()
            websockets(fleet)

            # Everything that can be open while the server stops.
            client, stream, status, _ = upgrade("/plain/ws")
            check(status == 101, status)
            events = http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
            events.request("GET", "/plain/events")
            wait_for("both are open", lambda: open_requests() == 2)
            process.stdin.write(f"FROM quackapi_stop({PORT});\nSELECT 'stopped' AS now;\n")
            started = time.monotonic()
            process.stdin.close()
            read_frame(stream)
            check(stream.read() == b"", "a stopped server ends the session")
            events.close()
            process.wait(timeout=20)
            check(time.monotonic() - started < 5, "and stops soon")
            print("Mounts with several targets: ok")
        except BaseException:
            output.seek(0)
            print(output.read())
            raise
        finally:
            if process.poll() is None:
                process.kill()
            fleet.stop()


if __name__ == "__main__":
    main()
