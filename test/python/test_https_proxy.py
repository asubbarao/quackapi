"""HTTPS through a proxy, with the Caddy and nginx configurations of docs/guide/https.md.

Usage: python test/python/test_https_proxy.py DUCKDB_BINARY QUACKAPI_EXTENSION

Needs openssl, nginx and caddy on the PATH. The certificate is made here.
"""

import base64
import json
import os
import re
import socket
import ssl
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

GUIDE = Path(__file__).parents[2] / "docs" / "guide" / "https.md"
FORGED = "203.0.113.9"


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def config(language):
    return re.search(rf"```{language}\n(.*?)```", GUIDE.read_text(), re.S).group(1)


def replace(text, old, new):
    assert old in text, f"{old!r} is no longer in {GUIDE.name}"
    return text.replace(old, new)


def serve_sql(extension, port, options):
    return f"""
LOAD '{extension}';
CREATE ROUTE hello GET '/hello' AS SELECT 'hello' AS text;
CREATE ROUTE size POST '/size' BODY BLOB AS SELECT octet_length($body) AS size;
CREATE ROUTE limited GET '/limited' RATE LIMIT 2 PER 60 BY ip AS SELECT 'ok' AS text;
CREATE ROUTE client GET '/client/:id' AS
    SELECT client_ip FROM quackapi_requests() WHERE path = '/seen/' || $id;
CREATE STREAM ticks GET '/ticks' WITH (interval = '200ms') AS SELECT now() AS ts;
CREATE STREAM shout WS '/shout' AS SELECT upper($message) AS said;
SELECT * FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', block := true {options});
"""


def run(binary, sql):
    return subprocess.run([binary, "-unsigned", "-csv", "-c", sql], capture_output=True, text=True, timeout=30)


@contextmanager
def running(command, port, **options):
    process = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, **options)
    try:
        deadline = time.monotonic() + 20
        while True:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                break
            except OSError:
                if process.poll() is not None or time.monotonic() > deadline:
                    process.kill()
                    raise RuntimeError(f"{command[0]} did not start: {process.communicate()[1]}")
                time.sleep(0.05)
        yield
    finally:
        process.terminate()
        try:
            process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()


class Client:
    """One connection, over TLS when it is given a context."""

    def __init__(self, port, tls=None, source="127.0.0.1"):
        connection = socket.create_connection(("127.0.0.1", port), timeout=10, source_address=(source, 0))
        self.socket = tls.wrap_socket(connection, server_hostname="localhost") if tls else connection
        self.host = f"localhost:{port}"
        self.stream = self.socket.makefile("rb")

    def send(self, path, method="GET", body=b"", headers=()):
        lines = [f"{method} {path} HTTP/1.1", f"Host: {self.host}", *headers]
        if body:
            lines += ["Content-Type: application/octet-stream", f"Content-Length: {len(body)}"]
        self.socket.sendall("\r\n".join(lines + ["", ""]).encode() + body)
        status = int(self.stream.readline().split()[1])
        received = {}
        while (line := self.stream.readline().strip()) != b"":
            name, value = line.decode().split(":", 1)
            received[name.lower()] = value.strip()
        return status, received

    def request(self, path, **options):
        status, headers = self.send(path, **options)
        if "content-length" in headers:
            return status, self.stream.read(int(headers["content-length"]))
        body = b""
        while size := int(self.stream.readline(), 16):
            body += self.stream.read(size)
            self.stream.readline()
        self.stream.readline()
        return status, body

    def close(self):
        self.stream.close()
        self.socket.close()


def client_ip(port, name, headers=(), tls=None, source="127.0.0.1", ask=None):
    """The address quackapi recorded for a request sent this way."""
    client = Client(port, tls, source)
    client.request(f"/seen/{name}", headers=headers)
    client.close()
    reader = Client(ask or port)
    deadline = time.monotonic() + 5
    while True:
        rows = json.loads(reader.request(f"/client/{name}")[1])
        if rows or time.monotonic() > deadline:
            reader.close()
            return rows[0]["client_ip"]
        time.sleep(0.02)


def check_proxy(name, port, backend, tls):
    # Not 127.0.0.1: that is the proxy's own address, which quackapi looks past.
    client = Client(port, tls, source="127.0.0.4")
    assert client.request("/hello") == (200, b"hello")
    # Over nginx's own default of 1 MB.
    answer = client.request("/size", method="POST", body=b"x" * 2_000_000)
    assert answer == (200, b'[{"size":2000000}]'), answer

    # Longer than the proxy keeps an idle connection to quackapi, on the same connection from the client.
    time.sleep(6)
    assert client.request("/size", method="POST", body=b"x") == (200, b'[{"size":1}]')

    # Many open connections, more than quackapi has workers.
    crowd = [Client(port, tls) for _ in range(64)]
    for _ in range(3):
        assert {member.request("/hello") for member in crowd} == {(200, b"hello")}
    for member in crowd:
        member.close()

    # Each visitor has their own limit, whatever they claim.
    assert [client.request("/limited")[0] for _ in range(3)] == [200, 200, 429]
    forged = [f"X-Forwarded-For: {FORGED}"]
    assert client.request("/limited", headers=forged)[0] == 429
    other = Client(port, tls, source="127.0.0.2")
    assert other.request("/limited")[0] == 200
    other.close()
    assert client_ip(port, f"{name}-forged", forged, tls, "127.0.0.3", ask=backend) == "127.0.0.3"
    client.close()

    # Events arrive while the stream is still open.
    events = Client(port, tls)
    status, headers = events.send("/ticks")
    assert status == 200 and headers["content-type"].startswith("text/event-stream"), headers
    started = time.monotonic()
    seen = 0
    while seen < 3:
        seen += events.stream.readline().startswith(b"data:")
    assert time.monotonic() - started < 5
    events.close()

    # A browser sends the https origin of the page.
    browser = Client(port, tls)
    upgrade = [
        "Upgrade: websocket",
        "Connection: Upgrade",
        "Sec-WebSocket-Version: 13",
        "Sec-WebSocket-Key: " + base64.b64encode(os.urandom(16)).decode(),
        f"Origin: https://{browser.host}",
    ]
    assert browser.send("/shout", headers=upgrade)[0] == 101
    browser.socket.sendall(b"\x81\x85\x00\x00\x00\x00hello")
    length = browser.stream.read(2)[1]
    assert b"HELLO" in browser.stream.read(length)
    browser.close()


def main():
    binary, extension = sys.argv[1:]
    binary = str(Path(binary).resolve())
    extension = str(Path(extension).resolve()).replace("'", "''")

    for value in ("localhost", "10.0.0.0/8", ""):
        refused = run(binary, f"LOAD '{extension}'; FROM quackapi_serve({free_port()}, trusted_proxies := '{value}');")
        assert "trusted_proxies must be a comma-separated list of IP addresses" in refused.stderr, (value, refused)

    with tempfile.TemporaryDirectory() as folder:
        cert, key = f"{folder}/cert.pem", f"{folder}/key.pem"
        make = (
            "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost -addext subjectAltName=DNS:localhost"
        )
        subprocess.run([*make.split(), "-keyout", key, "-out", cert], check=True, capture_output=True)
        tls = ssl.create_default_context(cafile=cert)

        # Without the option the header is ignored.
        port = free_port()
        with running([binary, "-unsigned", "-c", serve_sql(extension, port, "")], port):
            assert client_ip(port, "untrusting", [f"X-Forwarded-For: {FORGED}"]) == "127.0.0.1"

        for name in ("nginx", "caddy"):
            backend, front = free_port(), free_port()
            trusted = ", trusted_proxies := '127.0.0.1, ::1'"
            if name == "nginx":
                text = replace(config("nginx"), "/etc/ssl/api.example.com/fullchain.pem", cert)
                text = replace(text, "/etc/ssl/api.example.com/privkey.pem", key)
                text = replace(text, "listen 443", f"listen 127.0.0.1:{front}")
                # Started by root, nginx would run its workers as a user who cannot write in this folder.
                user = "user root;\n" if os.geteuid() == 0 else ""
                text = (
                    f"{user}pid {folder}/nginx.pid; error_log stderr; daemon off;\nevents {{}}\nhttp {{\naccess_log off;\n"
                    + "".join(
                        f"{kind}_temp_path {folder}/{kind};\n"
                        for kind in ("client_body", "proxy", "fastcgi", "uwsgi", "scgi")
                    )
                    + text
                    + "}\n"
                )
                command = ["nginx", "-p", folder, "-c", f"{folder}/nginx.conf"]
            else:
                text = replace(
                    config("caddyfile"), "api.example.com {", f"https://localhost:{front} {{\n\ttls {cert} {key}"
                )
                text = "{\n\tadmin off\n\tauto_https disable_redirects\n}\n" + text
                command = ["caddy", "run", "--adapter", "caddyfile", "--config", f"{folder}/caddy.conf"]
            Path(command[-1]).write_text(replace(text, "127.0.0.1:8000", f"127.0.0.1:{backend}"))
            environment = {**os.environ, "HOME": folder}
            with running([binary, "-unsigned", "-c", serve_sql(extension, backend, trusted)], backend):
                with running(command, front, env=environment):
                    check_proxy(name, front, backend, tls)
                    # The page at /docs calls the server it was loaded from.
                    page = Client(front, tls)
                    assert json.loads(page.request("/openapi.json")[1])["servers"][0]["url"] == "/"
                    page.close()

                # Some proxies add a header line instead of extending the one the visitor sent.
                lines = [f"X-Forwarded-For: {FORGED}", "X-Forwarded-For: 198.51.100.7"]
                assert client_ip(backend, "two-lines", lines) == "198.51.100.7"
                assert client_ip(backend, "chain", ["X-Forwarded-For: 198.51.100.7, 127.0.0.1"]) == "198.51.100.7"
                # A visitor who reaches quackapi directly is not believed.
                assert client_ip(backend, "direct", [f"X-Forwarded-For: {FORGED}"], source="127.0.0.2") == "127.0.0.2"
            print(f"{name}: HTTPS requests, streams, WebSockets and client addresses work")


if __name__ == "__main__":
    main()
