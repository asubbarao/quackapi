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
OPEN, CLOSED, HIDDEN = 18961, 18962, 18963

SETUP = f"""
LOAD '{EXTENSION}';
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS n;
CREATE ROUTE tokens GET '/tokens' PARAM x_token VARCHAR[] HEADER MIN_ITEMS 2 AS SELECT $x_token AS tokens;
CREATE ROUTE essay POST '/essay' AS SELECT length($text) AS n;
CREATE ROUTE typed POST '/typed' AS SELECT $name AS name;
CREATE ROUTE files POST '/files' PARAM files UPLOAD[] AS
  SELECT f.filename AS name, f.size AS size, md5(f.content) AS sum FROM unnest($files) t(f);
CREATE STREAM ticks WS '/ticks' AS SELECT 1 AS n;
CREATE AUTH staff AS API_KEY;
CREATE STREAM room WS '/rooms/:room' AS SELECT $room AS room;
CREATE STREAM staff_room WS '/rooms/staff' REQUIRE staff AS SELECT 'staff' AS room;
CREATE ROUTE limited GET '/limited' RATE LIMIT 2 PER 60 AS SELECT 1 AS n;
CREATE STREAM deep WS '/deep' AS SELECT ($message::JSON::VARIANT) IS NULL AS n;
CREATE STREAM boom WS '/boom' AS
  SELECT CASE WHEN $message::VARCHAR = 'x' THEN error('leak /etc/secret') ELSE 'ok' END AS n;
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


def upgrade_request(path, host):
    lines = [
        f"GET {path} HTTP/1.1",
        "Upgrade: websocket",
        "Sec-WebSocket-Version: 13",
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==",
        f"Host: {host}",
        "Connection: Upgrade",
    ]
    return ("\r\n".join(lines) + "\r\n\r\n").encode()


def upgrade(port, path, host):
    with socket.create_connection(("127.0.0.1", port), timeout=20) as client:
        client.sendall(upgrade_request(path, host))
        return int(client.recv(100).split()[1])


def the_more_specific_websocket_answers():
    check(upgrade(OPEN, "/rooms/lobby", "x") == 101, "a public WebSocket")
    check(upgrade(OPEN, "/rooms/staff", "x") == 401, "a WebSocket with REQUIRE beside a public pattern")


def nothing_gets_past_the_host_check():
    for path in ("/plain", "/page.html", "/docs", "/nowhere"):
        status, headers, _ = send(CLOSED, [f"GET {path} HTTP/1.1", "Host: evil.example"])
        check(status == 400, f"{path} with another host: {status}")
        check(headers.get("x-content-type-options") == "nosniff", f"{path}: security headers on a refusal")
    check(upgrade(CLOSED, "/ticks", "evil.example") == 400, "a WebSocket with another host")
    status, headers, body = send(CLOSED, ["GET /page.html HTTP/1.1", "Host: api.example"])
    check((status, body) == (200, b"<p>hi</p>"), f"static file: {status} {body}")
    check(headers.get("x-frame-options") == "DENY", "security headers on a static file")
    check(send(CLOSED, ["GET /health HTTP/1.1", "Host: 10.0.0.1"])[0] == 200, "a health check by address")


def an_invalid_content_length_is_refused():
    # Otherwise what it announces as a body would be read as the next request.
    smuggled = b"GET /plain HTTP/1.1\r\nHost: x\r\n\r\n"
    for value in (b"+5", b"-5", b"5 5", b"0x5", b"", b"9" * 40):
        with socket.create_connection(("127.0.0.1", OPEN), timeout=20) as client:
            client.sendall(b"GET /plain HTTP/1.1\r\nHost: x\r\nContent-Length: " + value + b"\r\n\r\n" + smuggled)
            answer = b""
            while chunk := client.recv(65536):
                answer += chunk
        check(answer.split()[1] == b"400", f"Content-Length {value!r} is refused: {answer[:40]}")
        check(answer.count(b"HTTP/1.1 ") == 1, f"Content-Length {value!r} smuggled a second request: {answer[:80]}")


def the_body_of_a_refused_upgrade_is_not_a_request():
    smuggled = b"GET /plain HTTP/1.1\r\nHost: x\r\n\r\n"
    request = upgrade_request("/plain", "x").replace(b"\r\n\r\n", b"\r\nContent-Length: %d\r\n\r\n" % len(smuggled))
    with socket.create_connection(("127.0.0.1", OPEN), timeout=20) as client:
        client.sendall(request + smuggled)
        client.shutdown(socket.SHUT_WR)
        answer = b""
        while chunk := client.recv(65536):
            answer += chunk
    check(answer.count(b"HTTP/1.1 ") == 1, f"a refused upgrade smuggled a second request: {answer[:80]}")


def websocket_close_reason(port, path, text):
    """Send one masked text message and return everything the server sends until it hangs up."""
    mask = b"\x01\x02\x03\x04"
    frame = bytes([0x81, 0x80 | len(text)]) + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(text))
    with socket.create_connection(("127.0.0.1", port), timeout=20) as client:
        client.sendall(upgrade_request(path, "x"))
        answer = b""
        while b"\r\n\r\n" not in answer:
            answer += client.recv(1)
        client.sendall(frame)
        answer = b""
        # A close frame: two bytes of header, two of status, then the reason.
        while len(answer) < 2 or len(answer) < 2 + answer[1]:
            chunk = client.recv(500)
            check(chunk, f"{path} closed without a reason: {answer!r}")
            answer += chunk
        return answer[4 : 2 + answer[1]].decode()


def a_websocket_error_honours_hide_errors():
    check("leak /etc/secret" in websocket_close_reason(OPEN, "/boom", b"x"), "the error, unless it is hidden")
    reason = websocket_close_reason(HIDDEN, "/boom", b"x")
    check(reason == "Internal Server Error", f"hide_errors on a WebSocket: {reason}")

    reason = websocket_close_reason(OPEN, "/deep", b"no json")
    check("Malformed JSON" in reason and "SELECT" not in reason, f"the close reason quotes the SQL: {reason}")


def a_websocket_message_has_the_nesting_limit():
    message = b"[" * 40_000 + b"]" * 40_000
    frame = b"\x81\xff" + len(message).to_bytes(8, "big") + bytes(4) + message
    with socket.create_connection(("127.0.0.1", OPEN), timeout=20) as client:
        client.sendall(upgrade_request("/deep", "x"))
        while b"\r\n\r\n" not in client.recv(4096):
            pass
        client.sendall(frame)
        check(b"nested more than 256 levels" in client.recv(4096), "a deeply nested message")


def an_ipv6_customer_is_one_client():
    def ask(address):
        return send(HIDDEN, ["GET /limited HTTP/1.1", "Host: x", f"X-Forwarded-For: {address}"])[0]

    seen = [ask(f"2001:db8:0:1::{i:x}") for i in range(1, 4)]
    check(seen == [200, 200, 429], f"addresses of one /64: {seen}")
    check(ask("2001:db8:0:2::1") == 200, "another /64")
    seen = [ask("::ffff:198.51.100.1"), ask("198.51.100.1"), ask("198.51.100.1"), ask("::ffff:198.51.100.2")]
    check(seen == [200, 200, 429, 200], f"IPv4 addresses, also when written as IPv6: {seen}")


def main():
    with tempfile.TemporaryDirectory() as folder:
        Path(folder, "page.html").write_text("<p>hi</p>")
        serve = f"""
SELECT * FROM quackapi_serve({OPEN}, http_client := 'httplib', access_log := false);
SELECT * FROM quackapi_serve({CLOSED}, http_client := 'httplib', access_log := false, static_dir := '{folder}',
  trusted_hosts := 'api.example', security_headers := true, strict_content_type := false);
SELECT * FROM quackapi_serve({HIDDEN}, http_client := 'httplib', access_log := false, hide_errors := true,
  trusted_proxies := '127.0.0.1');
"""
        with subprocess.Popen([DUCKDB, "-unsigned"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True) as db:
            try:
                db.stdin.write(SETUP + serve)
                db.stdin.flush()
                wait(db, OPEN)
                wait(db, CLOSED)
                wait(db, HIDDEN)
                requests_reach_the_handler()
                a_body_needs_its_content_type()
                nothing_gets_past_the_host_check()
                the_more_specific_websocket_answers()
                an_invalid_content_length_is_refused()
                the_body_of_a_refused_upgrade_is_not_a_request()
                a_websocket_error_honours_hide_errors()
                a_websocket_message_has_the_nesting_limit()
                an_ipv6_customer_is_one_client()
            finally:
                db.kill()
    print("Web edge: ok")


if __name__ == "__main__":
    main()
