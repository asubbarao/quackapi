"""API keys over HTTP: a revoked key stops at once, a quota is exact under load, and usage survives a restart.

Usage: python test/python/test_api_keys.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import base64
import http.client
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from pathlib import Path

ADMIN = "admin-key-used-only-in-this-test"
SETUP = f"""
CREATE AUTH clients AS API_KEY;
CREATE AUTH admins AS API_KEY;
FROM quackapi_add_api_key('admins', '{ADMIN}', 'admin');
CREATE ROUTE open GET '/open' REQUIRE clients AS SELECT $claims_sub AS sub;
CREATE ROUTE orders GET '/orders' REQUIRE clients SCOPE 'orders:read' AS SELECT 1 AS id;
CREATE STREAM ticks GET '/ticks' WITH (interval = '100ms') REQUIRE clients SCOPE 'orders:read' AS SELECT 1 AS tick;
CREATE STREAM echo WS '/echo' REQUIRE clients AS SELECT $message AS said;
CREATE ROUTE new_key POST '/keys' REQUIRE admins PARAM subject VARCHAR PARAM scopes VARCHAR DEFAULT '' PARAM quota BIGINT DEFAULT NULL
  AS FROM quackapi_create_api_key('clients', $subject, scopes := string_split($scopes, ' '),
                                  quota := $quota, quota_per := CASE WHEN $quota IS NULL THEN NULL ELSE 'day' END);
CREATE ROUTE rotate POST '/keys/:key_id/rotate' REQUIRE admins AS FROM quackapi_rotate_api_key($key_id);
CREATE ROUTE revoke DELETE '/keys/:key_id' REQUIRE admins AS SELECT quackapi_revoke_api_key($key_id) AS revoked;
CREATE TABLE stock AS SELECT 7 AS n;
CREATE ROUTE cached GET '/cached' REQUIRE admins CACHE AS SELECT n FROM stock;
CREATE ROUTE usage GET '/usage' REQUIRE admins
  AS SELECT route, sum(requests)::BIGINT AS requests, sum(refused)::BIGINT AS refused
     FROM quackapi_api_key_usage() WHERE key_id = $key_id GROUP BY route;
FROM quackapi_save();
"""


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Client:
    """One connection that stays open, as an API client has."""

    def __init__(self, port, key):
        self.connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        self.headers = {"X-API-Key": key}

    def request(self, method, path, body=None):
        headers = dict(self.headers)
        if body is not None:
            body = json.dumps(body)
            headers["Content-Type"] = "application/json"
        self.connection.request(method, path, body, headers)
        response = self.connection.getresponse()
        return response.status, json.loads(response.read() or b"null"), response.headers

    def get(self, path):
        return self.request("GET", path)


def create_key(admin, subject, scopes="", quota=None):
    body = {"subject": subject, "scopes": scopes, "quota": quota}
    status, rows, _ = admin.request("POST", "/keys", body)
    assert status in (200, 201), (status, rows)
    return rows[0]["key_id"], rows[0]["api_key"]


def usage(admin, key_id):
    status, rows, _ = admin.get(f"/usage?key_id={key_id}")
    assert status == 200, rows
    return {row["route"]: (row["requests"], row["refused"]) for row in rows}


@contextmanager
def server(binary, extension, database):
    port = free_port()
    sql = f"""
LOAD '{extension}';
FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', worker_threads := 16, block := true,
                    restore := true);
"""
    with tempfile.TemporaryFile("w+") as errors:
        process = subprocess.Popen(
            [binary, "-unsigned", "-bail", str(database), "-c", sql], stdout=subprocess.DEVNULL, stderr=errors
        )
        try:
            deadline = time.monotonic() + 20
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port), timeout=1).close()
                    break
                except OSError:
                    errors.seek(0)
                    assert process.poll() is None, "the server ended early: " + errors.read()
                    assert time.monotonic() < deadline, "the server did not start"
                    time.sleep(0.05)
            yield port, process
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
            process.wait(timeout=20)


def check_revoke_under_load(port, admin):
    key_id, key = create_key(admin, "busy")
    revoked = threading.Event()
    started = threading.Barrier(9)

    def client():
        connection = Client(port, key)
        started.wait()
        last = 0
        for _ in range(100000):
            after_revoke = revoked.is_set()
            status = connection.get("/open")[0]
            assert status in (200, 401), status
            assert not (after_revoke and status == 200), "a request sent after the revoke was answered"
            if status == 401:
                return last
            last += 1
        raise AssertionError("the key never stopped")

    with ThreadPoolExecutor(8) as pool:
        clients = [pool.submit(client) for _ in range(8)]
        started.wait()
        time.sleep(0.5)
        assert admin.request("DELETE", f"/keys/{key_id}")[1] == [{"revoked": True}]
        revoked.set()
        answered = sum(future.result(timeout=30) for future in clients)
    assert usage(admin, key_id)["open"][0] == answered, "usage does not match what was answered"


def check_quota_under_load(port, admin):
    key_id, key = create_key(admin, "metered", quota=100)

    def client():
        connection = Client(port, key)
        return [connection.get("/open") for _ in range(40)]

    with ThreadPoolExecutor(8) as pool:
        answers = [answer for future in [pool.submit(client) for _ in range(8)] for answer in future.result()]
    statuses = [answer[0] for answer in answers]
    assert statuses.count(200) == 100 and statuses.count(429) == 220, statuses
    refused = next(answer for answer in answers if answer[0] == 429)
    assert refused[1] == {"detail": "API key quota exceeded"}
    assert 0 < int(refused[2]["Retry-After"]) <= 86400
    assert usage(admin, key_id) == {"open": (100, 220)}
    return key_id, key


def check_scopes(port, admin):
    _, plain = create_key(admin, "plain")
    status, body, headers = Client(port, plain).get("/orders")
    assert (status, body) == (403, {"detail": "Not enough permissions"})
    assert headers["WWW-Authenticate"] == 'Bearer scope="orders:read"'
    assert Client(port, plain).get("/ticks")[0] == 403
    _, scoped = create_key(admin, "scoped", "orders:read orders:write")
    assert Client(port, scoped).get("/orders")[0] == 200


def check_rotate(port, admin):
    key_id, old = create_key(admin, "rotated")
    client = Client(port, old)
    assert client.get("/open")[0] == 200
    new = admin.request("POST", f"/keys/{key_id}/rotate")[1][0]["api_key"]
    assert client.get("/open")[0] == 401
    assert Client(port, new).get("/open")[1] == [{"sub": "rotated"}]


def read_until_closed(stream, seconds):
    stream.settimeout(seconds)
    data = b""
    while chunk := stream.recv(4096):
        data += chunk
    return data


def check_streams_end(port, admin):
    key_id, key = create_key(admin, "listener", "orders:read")
    events = socket.create_connection(("127.0.0.1", port), timeout=10)
    events.sendall(f"GET /ticks HTTP/1.1\r\nHost: test\r\nConnection: close\r\nX-API-Key: {key}\r\n\r\n".encode())
    received = b""
    while received.count(b"data:") < 3:
        chunk = events.recv(4096)
        assert chunk, received
        received += chunk

    upgrade = base64.b64encode(os.urandom(16)).decode()
    session = socket.create_connection(("127.0.0.1", port), timeout=10)
    session.sendall(
        f"GET /echo HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        f"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {upgrade}\r\nX-API-Key: {key}\r\n\r\n".encode()
    )
    answer = session.recv(4096)
    assert b" 101 " in answer, answer

    assert admin.request("DELETE", f"/keys/{key_id}")[0] == 200
    begin = time.monotonic()
    read_until_closed(events, 5)
    # Take the close frame and answer it, or the server waits for its half of the goodbye.
    session.settimeout(5)
    frame = session.recv(4096)
    while len(frame) < 2 or len(frame) < 2 + frame[1]:
        chunk = session.recv(4096)
        assert chunk, frame
        frame += chunk
    assert frame[0] == 0x88 and b"revoked" in frame, frame
    session.close()
    events.close()
    assert time.monotonic() - begin < 3, "the streams outlived the key"


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    with tempfile.TemporaryDirectory() as directory:
        database = Path(directory) / "app.db"
        script = f"LOAD '{extension}';\n{SETUP}"
        subprocess.run([binary, "-unsigned", "-bail", str(database), "-c", script], check=True, timeout=60)

        with server(binary, extension, database) as (port, process):
            admin = Client(port, ADMIN)
            check_scopes(port, admin)
            check_rotate(port, admin)
            check_revoke_under_load(port, admin)
            check_streams_end(port, admin)
            quota_id, quota_key = check_quota_under_load(port, admin)
            revoked_id, revoked_key = create_key(admin, "gone")
            assert Client(port, revoked_key).get("/open")[0] == 200
            admin.request("DELETE", f"/keys/{revoked_id}")
            # Usage is written every 5 seconds. A killed server loses no more than that.
            time.sleep(6)
            # Those writes, to the same file, leave cached answers alone.
            admin.get("/cached")
            time.sleep(6)
            assert admin.get("/cached")[2]["X-Cache"] == "HIT", "saving the usage dropped a cached answer"
            process.kill()

        for path in Path(directory).iterdir():
            content = path.read_bytes()
            for secret in (ADMIN, quota_key, revoked_key):
                assert secret.encode() not in content, f"a key is in {path.name}"

        with server(binary, extension, database) as (port, process):
            admin = Client(port, ADMIN)
            assert Client(port, revoked_key).get("/open")[0] == 401, "a revoked key came back"
            assert usage(admin, quota_id) == {"open": (100, 220)}
            assert Client(port, quota_key).get("/open")[0] == 429, "the restart reset the quota"
            assert usage(admin, quota_id) == {"open": (100, 221)}

    print("API keys: passed")


if __name__ == "__main__":
    main()
