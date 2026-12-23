"""What only a socket shows: repeated headers, long forms, uploads, and the checks before any route.

Usage: python test/python/test_web_edge.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())
OPEN, CLOSED = 18961, 18962

SETUP = f"""
LOAD '{EXTENSION}';
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS n;
CREATE ROUTE tokens GET '/tokens' PARAM x_token VARCHAR[] HEADER MIN_ITEMS 2 AS SELECT $x_token AS tokens;
CREATE ROUTE essay POST '/essay' AS SELECT length($text) AS n;
CREATE ROUTE typed POST '/typed' AS SELECT $name AS name;
CREATE ROUTE files POST '/files' PARAM files UPLOAD[] AS
  SELECT f.filename AS name, f.size AS size, md5(f.content) AS sum FROM unnest($files) t(f);
CREATE STREAM ticks WS '/ticks' AS SELECT 1 AS n;
"""


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


def send(port, head, body=b""):
    """The status, headers and body of the answer to exactly these lines."""
    lines = list(head) + ["Connection: close"]
    if body:
        lines.append(f"Content-Length: {len(body)}")
    with socket.create_connection(("127.0.0.1", port), timeout=20) as client:
        client.sendall(("\r\n".join(lines) + "\r\n\r\n").encode() + body)
        answer = b""
        while chunk := client.recv(65536):
            answer += chunk
    top, _, content = answer.partition(b"\r\n\r\n")
    first, *rest = top.decode().split("\r\n")
    headers = {}
    for line in rest:
        name, _, value = line.partition(": ")
        headers[name.lower()] = value
    return int(first.split()[1]), headers, content


def wait(process, port):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline and process.poll() is None:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise SystemExit("FAILED: the server did not start")


def requests_reach_the_handler():
    status, _, body = send(OPEN, ["GET /tokens HTTP/1.1", "Host: x", "X-Token: a", "X-Token: b, c"])
    check((status, body) == (200, b'[{"tokens":["a","b, c"]}]'), f"repeated headers: {status} {body}")
    status, _, body = send(OPEN, ["GET /tokens HTTP/1.1", "Host: x", "X-Token: a"])
    check(status == 422 and b"too_short" in body, f"one header of two: {status} {body}")

    form = b"text=" + b"a" * 200_000
    status, _, body = send(
        OPEN, ["POST /essay HTTP/1.1", "Host: x", "Content-Type: application/x-www-form-urlencoded"], form
    )
    check((status, body) == (200, b'[{"n":200000}]'), f"long form: {status} {body[:100]}")

    contents = [bytes(range(256)) * 40, b"", b"\\x41 stays"]
    parts = b"".join(
        b'--XX\r\nContent-Disposition: form-data; name="files"; filename="f%d"\r\n\r\n%s\r\n' % (i, content)
        for i, content in enumerate(contents)
    )
    status, _, body = send(
        OPEN,
        ["POST /files HTTP/1.1", "Host: x", "Content-Type: multipart/form-data; boundary=XX"],
        parts + b"--XX--\r\n",
    )
    import hashlib
    import json

    expected = [
        {"name": f"f{i}", "size": len(content), "sum": hashlib.md5(content).hexdigest()}
        for i, content in enumerate(contents)
    ]
    check(status == 200 and sorted(json.loads(body), key=lambda f: f["name"]) == expected, f"files: {status} {body}")


def a_body_needs_its_content_type():
    status, _, body = send(OPEN, ["POST /typed HTTP/1.1", "Host: x"], b'{"name":"a"}')
    check(status == 422 and b"Content-Type" in body, f"no Content-Type: {status} {body}")
    status, _, body = send(CLOSED, ["POST /typed HTTP/1.1", "Host: api.example"], b'{"name":"a"}')
    check((status, body) == (200, b'[{"name":"a"}]'), f"strict_content_type := false: {status} {body}")
    status, _, _ = send(OPEN, ["POST /typed HTTP/1.1", "Host: x", "Content-Type: application/json"], b'{"name":"a"}')
    check(status == 200, f"with Content-Type: {status}")


def nothing_gets_past_the_host_check():
    for path in ("/plain", "/page.html", "/docs", "/nowhere"):
        status, headers, _ = send(CLOSED, [f"GET {path} HTTP/1.1", "Host: evil.example"])
        check(status == 400, f"{path} with another host: {status}")
        check(headers.get("x-content-type-options") == "nosniff", f"{path}: security headers on a refusal")
    websocket = [
        "GET /ticks HTTP/1.1",
        "Upgrade: websocket",
        "Sec-WebSocket-Version: 13",
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==",
    ]
    lines = [line for line in websocket] + ["Host: evil.example"]
    with socket.create_connection(("127.0.0.1", CLOSED), timeout=20) as client:
        client.sendall(("\r\n".join(lines + ["Connection: Upgrade"]) + "\r\n\r\n").encode())
        check(client.recv(100).split()[1] == b"400", "a WebSocket with another host")
    status, headers, body = send(CLOSED, ["GET /page.html HTTP/1.1", "Host: api.example"])
    check((status, body) == (200, b"<p>hi</p>"), f"static file: {status} {body}")
    check(headers.get("x-frame-options") == "DENY", "security headers on a static file")
    check(send(CLOSED, ["GET /health HTTP/1.1", "Host: 10.0.0.1"])[0] == 200, "a health check by address")


def main():
    with tempfile.TemporaryDirectory() as folder:
        Path(folder, "page.html").write_text("<p>hi</p>")
        serve = f"""
SELECT * FROM quackapi_serve({OPEN}, http_client := 'httplib', access_log := false);
SELECT * FROM quackapi_serve({CLOSED}, http_client := 'httplib', access_log := false, static_dir := '{folder}',
  trusted_hosts := 'api.example', security_headers := true, strict_content_type := false);
"""
        with subprocess.Popen([DUCKDB, "-unsigned"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True) as db:
            try:
                db.stdin.write(SETUP + serve)
                db.stdin.flush()
                wait(db, OPEN)
                wait(db, CLOSED)
                requests_reach_the_handler()
                a_body_needs_its_content_type()
                nothing_gets_past_the_host_check()
            finally:
                db.kill()
    print("Web edge: ok")


if __name__ == "__main__":
    main()
