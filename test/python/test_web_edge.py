"""What only a socket shows: repeated headers, long forms, uploads, and the checks before any route.

Usage: python test/python/test_web_edge.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import hashlib
import json
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())
OPEN, CLOSED, HIDDEN, ONE_STREAM = 18961, 18962, 18963, 18964

SETUP = f"""
LOAD '{EXTENSION}';
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS n;
CREATE ROUTE tokens GET '/tokens' PARAM x_token VARCHAR[] HEADER MIN_ITEMS 2 AS SELECT $x_token AS tokens;
CREATE ROUTE essay POST '/essay' AS SELECT length($text) AS n;
CREATE ROUTE typed POST '/typed' AS SELECT $name AS name;
CREATE ROUTE files POST '/files' PARAM files UPLOAD[] AS
  SELECT f.filename AS name, f.size AS size, md5(f.content) AS sum FROM unnest($files) t(f);
CREATE TABLE hits (n INTEGER);
CREATE ROUTE add POST '/add' STATUS 201 AS INSERT INTO hits VALUES (1) RETURNING n;
CREATE ROUTE own GET '/own' FORMAT binary AS
  SELECT '56'::BLOB AS body, 206 AS response_status, {{'Content-Range': 'bytes 5-6/10'}} AS response_headers;
CREATE ROUTE digits GET '/digits' FORMAT binary CACHE AS
  SELECT '0123456789'::BLOB AS body, 'text/plain' AS content_type, {{'ETag': '"v1"'}} AS response_headers;
CREATE ROUTE digits_none GET '/unranged' FORMAT binary AS
  SELECT '0123456789'::BLOB AS body, {{'Accept-Ranges': 'none'}} AS response_headers;
CREATE ROUTE long_text GET '/long' FORMAT binary AS
  SELECT repeat('0123456789', 1000)::BLOB AS body, 'text/plain' AS content_type, {{'ETag': '"v1"'}} AS response_headers;
CREATE ROUTE cookies POST '/cookies' ENVELOPE object AS
  SELECT ['a=1', 'b=2'] AS set_cookie, 'c=3' AS set_cookie, {{'X-Many': ['1', '2']}} AS response_headers, true AS ok;
CREATE ROUTE one_file POST '/one-file' PARAM d VARCHAR DEFAULT 'none' PARAM f UPLOAD DEFAULT NULL AS
  SELECT $d AS d, $f.filename AS name;
CREATE ERROR HANDLER FOR 414 AS SELECT 'handled ' || $status AS detail;
CREATE STREAM ticks WS '/ticks' AS SELECT 1 AS n;
CREATE ROUTE news GET '/news' FORMAT sse AS SELECT repeat('x', 2000) AS text;
CREATE AUTH staff AS API_KEY;
CREATE STREAM room WS '/rooms/:room' AS SELECT $room AS room;
CREATE STREAM staff_room WS '/rooms/staff' REQUIRE staff AS SELECT 'staff' AS room;
CREATE ROUTE limited GET '/limited' RATE LIMIT 2 PER 60 AS SELECT 1 AS n;
CREATE STREAM said WS '/said' AS SELECT upper($message) AS said;
CREATE STREAM seldom GET '/seldom' WITH (interval = '30s') AS SELECT 1 AS n;
CREATE GROUP bytes WITH (prefix = '/bytes');
CREATE MIDDLEWARE sees_bytes BEFORE GROUP bytes AS SELECT octet_length($body) = 10244 AS allow;
CREATE ROUTE raw PUT '/raw' GROUP bytes FORMAT binary BODY BLOB AS SELECT $body AS body;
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
    expected = [
        {"name": f"f{i}", "size": len(content), "sum": hashlib.md5(content).hexdigest()}
        for i, content in enumerate(contents)
    ]
    check(status == 200 and sorted(json.loads(body), key=lambda f: f["name"]) == expected, f"files: {status} {body}")


def ranges_are_for_answers_that_have_them():
    def get(path, wanted, *more, method="GET"):
        return send(OPEN, [f"{method} {path} HTTP/1.1", "Host: x", f"Range: {wanted}", *more])

    status, headers, body = get("/own", "bytes=5-6")
    check((status, body, headers["content-range"]) == (206, b"56", "bytes 5-6/10"), f"its own part: {status} {body}")
    status, _, body = get("/add", "bytes=100-", method="POST")
    check((status, body) == (201, b'[{"n":1}]'), f"not for POST: {status} {body}")
    for wanted in ("bytes=20-", "lines=1-2", "bytes=5-2", "bytes=x-"):
        check(get("/plain", wanted)[::2] == (200, b'[{"n":1}]'), f"{wanted} of rows")
    for wanted in ("lines=1-2", "bytes=5-2", "bytes=x-"):
        check(get("/digits", wanted)[::2] == (200, b"0123456789"), f"{wanted} is ignored")
    # Twice: from the handler and from the cache.
    for _ in range(2):
        status, headers, body = get("/digits", "bytes=5-6")
        check((status, body, headers["content-range"]) == (206, b"56", "bytes 5-6/10"), f"{status} {headers} {body}")
    check(get("/digits", "bytes=5-6", 'If-Range: "v1"')[0] == 206, "If-Range that matches")
    check(get("/digits", "bytes=5-6", 'If-Range: "v0"')[0] == 200, "If-Range of another version")
    check(get("/digits", "bytes=5-6", 'If-None-Match: "v1"')[0] == 304, "a copy that is current")
    status, headers, body = get("/digits", "bytes=20-")
    check(status == 416 and headers["content-range"] == "bytes */10" and b'{"detail":"' in body, f"{headers} {body}")
    check(get("/unranged", "bytes=5-6")[0] == 200, "the handler can say no")
    status, headers, _ = send(OPEN, ["HEAD /plain HTTP/1.1", "Host: x"])
    check(status == 200 and "accept-ranges" not in headers, "ranges are only promised where they are served")


def a_compressed_answer_has_a_weak_etag():
    status, headers, _ = send(OPEN, ["GET /long HTTP/1.1", "Host: x", "Accept-Encoding: gzip"])
    check(headers.get("content-encoding") == "gzip" and headers["etag"] == 'W/"v1"', headers)
    check("accept-ranges" not in headers, headers)
    status, headers, _ = send(OPEN, ["GET /long HTTP/1.1", "Host: x", "Accept-Encoding: gzip", 'If-None-Match: W/"v1"'])
    check(status == 304, status)
    check(send(OPEN, ["GET /long HTTP/1.1", "Host: x"])[1]["etag"] == '"v1"', "the plain one keeps its own")


def events_are_not_compressed():
    # Some proxies hold a compressed stream back until it ends.
    status, headers, body = send(OPEN, ["GET /news HTTP/1.1", "Host: x", "Accept-Encoding: gzip, zstd"])
    check(headers["content-type"] == "text/event-stream" and b'data: {"text":"xxx' in body, f"{headers} {body[:100]}")
    check("content-encoding" not in headers, headers)


def a_list_sends_a_header_for_each_element():
    with socket.create_connection(("127.0.0.1", OPEN), timeout=20) as client:
        client.sendall(b"POST /cookies HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: 0\r\n\r\n")
        answer = b""
        while chunk := client.recv(65536):
            answer += chunk
    lines = answer.decode().split("\r\n")
    for line in ("Set-Cookie: a=1", "Set-Cookie: b=2", "Set-Cookie: c=3", "X-Many: 1", "X-Many: 2", '{"ok":true}'):
        check(line in lines, f"{line}: {lines}")


def refused_requests_say_why():
    status, headers, body = send(OPEN, ["GET /plain HTTP/9.9", "Host: x"])
    check((status, body) == (400, b'{"detail":"The request could not be read"}'), f"{status} {body}")
    check(headers["content-type"] == "application/json" and headers["x-request-id"], headers)
    status, _, body = send(OPEN, [f"GET /plain?{'x' * 9000} HTTP/1.1", "Host: x"])
    check((status, body) == (414, b'{"detail":"handled 414"}'), f"an error handler sees it: {status} {body}")
    status, headers, body = send(HIDDEN, ["GET /plain HTTP/9.9", "Host: x"])
    check(status == 400 and headers["content-type"] == "application/problem+json", f"{headers} {body}")


def forms_are_read_as_browsers_write_them():
    def post(path, body):
        head = [f"POST {path} HTTP/1.1", "Host: x", "Content-Type: multipart/form-data; boundary=b"]
        return send(OPEN, head, body)[::2]

    check(post("/one-file", b"--b--\r\n") == (200, b'[{"d":"none","name":null}]'), "a form without fields")
    check(post("/files", b"--b--\r\n")[0] == 422, "which has no files")
    check(post("/one-file", b"no form at all") == (400, b'{"detail":"The form could not be read"}'), "no form")
    for sent, name in (
        (b'filename="report;v2.csv"', b"report;v2.csv"),
        (b'filename="a=b.csv"', b"a=b.csv"),
        (b'filename="a\\"b;c.csv"', b'a\\"b;c.csv'),
        (b'filename="C:\\dir\\a.csv"', b"C:\\\\dir\\\\a.csv"),
        (b"filename=plain.csv", b"plain.csv"),
        (b"filename=\"x\"; filename*=UTF-8''a%3Bb.csv", b"a;b.csv"),
    ):
        part = b'--b\r\nContent-Disposition: form-data; name="f"; ' + sent + b"\r\n\r\nx\r\n--b--\r\n"
        status, body = post("/one-file", part)
        check((status, body) == (200, b'[{"d":"none","name":"' + name + b'"}]'), f"{sent}: {status} {body}")
    mixed = b'--b\r\nContent-Disposition: form-data; name="files"; filename="a"\r\n\r\nx\r\n'
    mixed += b'--b\r\nContent-Disposition: form-data; name="files"\r\n\r\nnotafile\r\n--b--\r\n'
    status, body = post("/files", mixed)
    check(status == 422 and b'["body","files"]' in body, f"a text among the files: {status} {body}")


def a_body_needs_its_content_type():
    status, _, body = send(OPEN, ["POST /typed HTTP/1.1", "Host: x"], b'{"name":"a"}')
    check(status == 422 and b"Content-Type" in body, f"no Content-Type: {status} {body}")
    status, _, body = send(CLOSED, ["POST /typed HTTP/1.1", "Host: api.example"], b'{"name":"a"}')
    check((status, body) == (200, b'[{"name":"a"}]'), f"strict_content_type := false: {status} {body}")
    status, _, _ = send(OPEN, ["POST /typed HTTP/1.1", "Host: x", "Content-Type: application/json"], b'{"name":"a"}')
    check(status == 200, f"with Content-Type: {status}")


def a_raw_body_is_the_body():
    content = bytes(range(256)) * 40 + b"\\x41"
    head = ["PUT /bytes/raw?body=query HTTP/1.1", "Host: x", "body: header", "Content-Type: application/octet-stream"]
    status, _, body = send(OPEN, head, content)
    check((status, body) == (200, content), f"every byte, and nothing else named body: {status} {body[:80]}")


def upgrade_request(path, host, *more):
    lines = [
        f"GET {path} HTTP/1.1",
        "Upgrade: websocket",
        "Sec-WebSocket-Version: 13",
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==",
        f"Host: {host}",
        "Connection: Upgrade",
        *more,
    ]
    return ("\r\n".join(lines) + "\r\n\r\n").encode()


def upgrade(port, path, host, *more):
    with socket.create_connection(("127.0.0.1", port), timeout=20) as client:
        client.sendall(upgrade_request(path, host, *more))
        return int(client.recv(100).split()[1])


def the_more_specific_websocket_answers():
    check(upgrade(OPEN, "/rooms/lobby", "x") == 101, "a public WebSocket")
    check(upgrade(OPEN, "/rooms/staff", "x") == 401, "a WebSocket with REQUIRE beside a public pattern")


def a_page_of_another_site_opens_no_websocket():
    # A browser sends the cookies of this site along, and has no other check for WebSockets.
    for origin, status in (("http://evil.example", 403), ("null", 403), ("http://x", 101)):
        check(upgrade(OPEN, "/ticks", "x", f"Origin: {origin}") == status, f"a WebSocket from {origin}")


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
    for value in (b"+5", b"-5", b"5 5", b"0x5", b"", b"9" * 40, b"%d, %d" % (len(smuggled), len(smuggled))):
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


def frame(content, kind=0x81):
    mask = b"\x01\x02\x03\x04"
    size = bytes([0x80 | len(content)]) if len(content) < 126 else b"\xff" + len(content).to_bytes(8, "big")
    return bytes([kind]) + size + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(content))


def a_websocket_survives_bytes_that_are_no_text():
    with socket.create_connection(("127.0.0.1", OPEN), timeout=20) as client:
        answers = client.makefile("rb")
        client.sendall(upgrade_request("/said", "x"))
        while answers.readline().strip():
            pass
        for content, kind, expected in ((b"\xff\xfe", 0x82, b'"detail"'), (b"hi", 0x81, b'{"said":"HI"}')):
            client.sendall(frame(content, kind))
            size = answers.read(2)[1]
            answer = answers.read(size if size < 126 else int.from_bytes(answers.read(2), "big"))
            check(expected in answer, f"{content}: {answer}")


def streams_share_a_limit_and_end_when_the_server_stops(db):
    with socket.create_connection(("127.0.0.1", ONE_STREAM), timeout=20) as first:
        first.sendall(upgrade_request("/said", "x"))
        check(b" 101 " in first.recv(100), "the first stream")
        check(upgrade(ONE_STREAM, "/said", "x") == 503, "a stream over max_streams")
        check(send(ONE_STREAM, ["GET /plain HTTP/1.1", "Host: x"])[0] == 200, "requests need no stream")
    deadline = time.monotonic() + 10
    while True:
        # A stream that ended makes room, here for one that sends its next event in 30 seconds.
        client = socket.create_connection(("127.0.0.1", ONE_STREAM), timeout=20)
        client.sendall(b"GET /seldom HTTP/1.1\r\nHost: x\r\n\r\n")
        answer = client.recv(1000)
        if b" 200 " in answer:
            break
        check(time.monotonic() < deadline, f"a stream that ended keeps its place: {answer}")
        time.sleep(0.05)
    check(upgrade(ONE_STREAM, "/said", "x") == 503, "event streams and WebSockets count together")
    db.stdin.write(f"FROM quackapi_stop({ONE_STREAM});\n")
    db.stdin.flush()
    while client.recv(1000):
        pass  # recv() fails after 20 seconds.


def websocket_close_reason(port, path, text):
    """Send one masked text message and return everything the server sends until it hangs up."""
    with socket.create_connection(("127.0.0.1", port), timeout=20) as client:
        client.sendall(upgrade_request(path, "x"))
        answer = b""
        while b"\r\n\r\n" not in answer:
            answer += client.recv(1)
        client.sendall(frame(text))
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
    check("valid JSON" in reason and "SELECT" not in reason, f"the answer quotes the SQL: {reason}")


def a_websocket_message_has_the_nesting_limit():
    message = b"[" * 40_000 + b"]" * 40_000
    reason = websocket_close_reason(OPEN, "/deep", message)
    check("nested more than 256 levels" in reason, f"a deeply nested message: {reason}")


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
  error_format := 'problem', trusted_proxies := '127.0.0.1');
SELECT * FROM quackapi_serve({ONE_STREAM}, http_client := 'httplib', access_log := false, max_streams := 1);
"""
        with subprocess.Popen([DUCKDB, "-unsigned"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True) as db:
            try:
                db.stdin.write(SETUP + serve)
                db.stdin.flush()
                wait(db, OPEN)
                wait(db, CLOSED)
                wait(db, HIDDEN)
                wait(db, ONE_STREAM)
                requests_reach_the_handler()
                ranges_are_for_answers_that_have_them()
                a_compressed_answer_has_a_weak_etag()
                events_are_not_compressed()
                a_list_sends_a_header_for_each_element()
                refused_requests_say_why()
                forms_are_read_as_browsers_write_them()
                a_body_needs_its_content_type()
                a_raw_body_is_the_body()
                nothing_gets_past_the_host_check()
                the_more_specific_websocket_answers()
                a_page_of_another_site_opens_no_websocket()
                a_websocket_survives_bytes_that_are_no_text()
                streams_share_a_limit_and_end_when_the_server_stops(db)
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
