"""CREATE MOUNT: what no route answers goes on to another server, and its answer comes back unchanged.

Usage: python test/python/test_mount.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import base64
import gzip
import http.client
import json
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())
PORT, BEHIND, CLOSED = 18971, 18972, 18973
BIG = b"0123456789abcdef" * 200_000

SETUP = f"""
LOAD '{EXTENSION}';
CREATE AUTH login AS API_KEY;
SELECT * FROM quackapi_add_api_key('login', 'k1', 'ada');
CREATE ROUTE moved GET '/moved' AS SELECT 'here' AS place;
CREATE ROUTE inside GET '/legacy/inside' AS SELECT 'here' AS place;
CREATE MOUNT rest AT '/' TO 'http://127.0.0.1:{BEHIND}';
CREATE MOUNT legacy AT '/legacy' TO 'http://127.0.0.1:{BEHIND}/v1' CORS 'https://app.example.com';
CREATE MOUNT private AT '/private' TO 'http://127.0.0.1:{BEHIND}' REQUIRE login;
CREATE MOUNT asked AT '/asked' TO 'http://127.0.0.1:{BEHIND}' REQUIRE login WITH (forward_credential = true);
CREATE AUTH anywhere AS API_KEY (QUERY 'key', COOKIE 'visit');
SELECT * FROM quackapi_add_api_key('anywhere', 'k2', 'bob');
CREATE MOUNT keyed AT '/keyed' TO 'http://127.0.0.1:{BEHIND}' REQUIRE anywhere
  WITH (header = 'Authorization: Bearer own', header = 'X-Plan: a, b');
CREATE TABLE callers (path VARCHAR, who VARCHAR, status INTEGER);
CREATE MIDDLEWARE audit AFTER ALL AS
  INSERT INTO callers SELECT $path, $claims_sub, $status WHERE $path LIKE '/admins/%';
CREATE MOUNT admins AT '/admins' TO 'http://127.0.0.1:{BEHIND}' REQUIRE login SCOPE 'admin';
CREATE ROUTE callers GET '/callers' AS FROM callers;
CREATE MOUNT gone AT '/gone' TO 'http://127.0.0.1:{CLOSED}';
"""


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


class Behind(BaseHTTPRequestHandler):
    """The other server. It answers most requests with what it received."""

    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def reply(self, status, body, **headers):
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def answer(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        path = self.path.split("?")[0]
        if path == "/big":
            return self.reply(200, BIG, Content_Type="application/octet-stream")
        if path == "/gzip":
            return self.reply(200, gzip.compress(b"packed"), Content_Type="text/plain", Content_Encoding="gzip")
        if path == "/part":
            return self.reply(206, b"xy", Content_Type="text/plain", Content_Range="bytes 100-101/200")
        if path == "/teapot":
            return self.reply(418, b"short and stout", Content_Type="text/plain", X_Pot="full")
        if path == "/v1/away":
            origin = f"http://127.0.0.1:{BEHIND}"
            return self.reply(307, b"", Location=f"{origin}/v1/items/?a=1", Access_Control_Allow_Origin="*")
        if path == "/v1/to":
            return self.reply(307, b"", Location=self.path.split("?", 1)[1])
        if path in ("/events", "/cut"):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for number in range(3):
                event = f"data: {number}\n\n".encode()
                self.wfile.write(b"%x\r\n%s\r\n" % (len(event), event))
                self.wfile.flush()
                if path == "/cut":
                    self.close_connection = True
                    return None
                time.sleep(0.4)
            self.wfile.write(b"0\r\n\r\n")
            return None
        if path == "/closing":
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b"until I hang up")
            self.close_connection = True
            return None
        if path == "/slow":
            time.sleep(4)
        seen = {
            "method": self.command,
            "path": self.path,
            "headers": {name.lower(): value for name, value in self.headers.items()},
            "body": base64.b64encode(body).decode(),
        }
        self.send_response(201)
        self.send_header("Set-Cookie", "a=1")
        self.send_header("Set-Cookie", "b=2")
        self.send_header("Content-Type", "application/json")
        text = json.dumps(seen).encode()
        self.send_header("Content-Length", str(len(text)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(text)
        return None

    do_GET = do_HEAD = do_POST = do_PUT = do_PATCH = do_DELETE = do_OPTIONS = answer


def ask(method, path, body=None, headers=None):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    connection.request(method, path, body=body, headers=headers or {})
    response = connection.getresponse()
    return response, response.read()


def checks():
    for path in ("/moved", "/legacy/inside"):
        check(json.loads(ask("GET", path)[1]) == [{"place": "here"}], f"{path} is a route of this server")

    response, body = ask(
        "POST",
        "/any/a%2Fb%20c?x=1&x=%26",
        b"\x00raw",
        {
            "Content-Type": "application/x-thing",
            "X-Mine": "yes",
            "X-Forwarded-For": "6.6.6.6",
            "X-Auth-Subject": "root",
            "X_Auth_Subject": "root",
            "X_Forwarded_For": "6.6.6.6",
            "Connection": "close, X-Mine",
        },
    )
    seen = json.loads(body)
    check(response.status == 201, response.status)
    check(response.headers.get_all("Set-Cookie") == ["a=1", "b=2"], "every cookie arrives")
    check(response.headers["X-Request-ID"], "the answer has a request id")
    check(seen["method"] == "POST" and seen["path"] == "/any/a%2Fb%20c?x=1&x=%26", seen["path"])
    check(base64.b64decode(seen["body"]) == b"\x00raw", "the body arrives as it was")
    sent = seen["headers"]
    check(sent["x-mine"] == "yes" and sent["content-type"] == "application/x-thing", sent)
    check(sent["host"] == f"127.0.0.1:{BEHIND}" and sent["x-forwarded-host"] == f"127.0.0.1:{PORT}", sent)
    check(sent["x-forwarded-for"] == "127.0.0.1", "a client cannot choose its address")
    check("x-auth-subject" not in sent, "a client cannot say who it is")
    # CGI and WSGI servers give these the same name as the ones with dashes.
    check("x_auth_subject" not in sent and "x_forwarded_for" not in sent, "nor with underscores")
    check(sent["x-request-id"] == response.headers["X-Request-ID"], "both servers log the same request id")

    # Methods of one path can live on both sides.
    check(json.loads(ask("DELETE", "/moved")[1])["method"] == "DELETE", "other methods of a path go on")
    check(ask("HEAD", "/any")[0].status == 201, "HEAD")

    form = b'--B\r\nContent-Disposition: form-data; name="a"\r\n\r\none\r\n'
    form += b'--B\r\nContent-Disposition: form-data; name="f"; filename="x.bin"\r\nContent-Type: image/png\r\n\r\n\x00\r\n\xff\r\n--B--\r\n'
    seen = json.loads(ask("POST", "/form", form, {"Content-Type": "multipart/form-data; boundary=B"})[1])
    body = base64.b64decode(seen["body"])
    boundary = seen["headers"]["content-type"].split("boundary=")[1].encode()
    check(body == form.replace(b"--B", b"--" + boundary), body)
    seen = json.loads(ask("POST", "/form", b"a=1&b=2", {"Content-Type": "application/x-www-form-urlencoded"})[1])
    check(base64.b64decode(seen["body"]) == b"a=1&b=2" and seen["path"] == "/form", seen)

    # A path in the address takes the place of the mount's own.
    check(json.loads(ask("GET", "/legacy/x?q=1")[1])["path"] == "/v1/x?q=1", "the prefix is replaced")
    check(json.loads(ask("GET", "/legacy")[1])["path"] == "/v1", "the mount's own path")
    check(json.loads(ask("GET", "/legacy/")[1])["path"] == "/v1/", "with a slash only when the client wrote one")
    check(json.loads(ask("GET", "/legacy?a=1")[1])["path"] == "/v1?a=1", "and a query")
    for behind, here in (
        ("/v1", "/legacy"),
        ("/v1?a=1", "/legacy?a=1"),
        ("/v1/x?a=1", "/legacy/x?a=1"),
        ("/v10", "/v10"),
    ):
        for origin in ("", f"http://127.0.0.1:{BEHIND}"):
            sent = ask("GET", f"/legacy/to?{origin}{behind}")[0].headers["Location"]
            check(sent == here or (behind == "/v10" and sent == origin + behind), f"{origin}{behind}: {sent}")
    check(json.loads(ask("GET", "/%6cegacy/x")[1])["path"] == "/v1/x", "an encoded prefix")
    check(json.loads(ask("GET", "/legacyx")[1])["path"] == "/legacyx", "only whole path segments count")
    for path in ("/legacy/../secret", "/legacy/%2e%2e/secret", "/legacy/..%2fsecret"):
        check(ask("GET", path)[0].status == 404, f"{path} stays below the mount")
    response, _ = ask("GET", "/legacy/away", headers={"Origin": "https://app.example.com"})
    check(response.status == 307 and response.headers["Location"] == "/legacy/items/?a=1", response.headers["Location"])
    check(response.headers.get_all("Access-Control-Allow-Origin") == ["https://app.example.com"], "one CORS answer")
    response, _ = ask(
        "OPTIONS",
        "/legacy/x",
        headers={"Origin": "https://app.example.com", "Access-Control-Request-Method": "PUT"},
    )
    check(response.status == 204 and response.headers["Access-Control-Allow-Origin"], "CORS is answered here")
    check(json.loads(ask("OPTIONS", "/any")[1])["method"] == "OPTIONS", "without CORS here, OPTIONS goes on")

    check(ask("GET", "/private/x")[0].status == 401, "REQUIRE")
    # The other server may read each of these as /private/x, so the mount at / must not pass them on.
    for path in (
        "//private/x",
        "/./private/x",
        "/%2Fprivate/x",
        "/%2e/private/x",
        "/%5Cprivate/x",
        "/private;v=1/x",
        "/x/..;/private/x",
        "/;/private/x",
        "/Private/x",
        "/%50RIVATE",
    ):
        check(ask("GET", path)[0].status == 404, f"{path} does not get past REQUIRE")
    check(json.loads(ask("GET", "/any//b")[1])["path"] == "/any//b", "other doubled slashes stay as they are")
    check(ask("GET", "/a;v=1/private;b")[0].status == 201, "a semicolon elsewhere in a path")
    seen = json.loads(ask("GET", "/private/x", headers={"X-API-Key": "k1"})[1])
    check(seen["path"] == "/x" and seen["headers"]["x-auth-subject"] == "ada", seen)
    check("x-api-key" not in seen["headers"], "the key that REQUIRE checked is not sent on")
    ask("GET", "/admins/a", headers={"X-API-Key": "k1"})
    ask("GET", "/admins/b")
    rows = {(row["path"], row["who"], row["status"]) for row in json.loads(ask("GET", "/callers")[1])}
    expected = {("/admins/a", "ada", 403), ("/admins/b", None, 401)}
    check(rows == expected, f"AFTER ALL knows who was refused: {rows}")
    own = {"X-API-Key": "k1", "Authorization": "Bearer the-apps-own", "Cookie": "theirs=1"}
    sent = json.loads(ask("GET", "/private/x", headers=own)[1])["headers"]
    check(sent["authorization"] == "Bearer the-apps-own" and sent["cookie"] == "theirs=1", sent)
    sent = json.loads(ask("GET", "/private/x", headers={"Authorization": "Bearer k1"})[1])["headers"]
    check(sent["x-auth-subject"] == "ada" and "authorization" not in sent, "also when it came as a bearer token")
    check(json.loads(ask("GET", "/asked/x", headers=own)[1])["headers"]["x-api-key"] == "k1", "forward_credential")
    seen = json.loads(ask("GET", "/keyed/x?a=1&key=k2&b=2", headers={"x_plan": "c", "Authorization": "mine"})[1])
    sent = seen["headers"]
    check(seen["path"] == "/x?a=1&b=2" and sent["x-auth-subject"] == "bob", seen)
    check(sent["authorization"] == "Bearer own" and sent["x-plan"] == "a, b" and "x_plan" not in sent, sent)
    seen = json.loads(ask("GET", "/keyed/x", headers={"Cookie": "a=1; visit=k2; b=2"})[1])
    check(seen["path"] == "/x" and seen["headers"]["cookie"] == "a=1; b=2", seen)
    check(json.loads(ask("GET", "/keyed/x?key=k2")[1])["path"] == "/x", "nothing left of the query")

    response, body = ask("GET", "/teapot")
    check(
        (response.status, body, response.headers["X-Pot"]) == (418, b"short and stout", "full"), "its errors are kept"
    )
    response, body = ask("GET", "/gzip")
    check(gzip.decompress(body) == b"packed" and response.headers["Content-Encoding"] == "gzip", "encoded answers")
    response, body = ask("GET", "/part", headers={"Range": "bytes=100-101"})
    part = (response.status, body, response.headers["Content-Range"])
    check(part == (206, b"xy", "bytes 100-101/200"), f"a part of a file: {part}")
    response, body = ask("GET", "/big")
    check(body == BIG and response.headers["Content-Length"] == str(len(BIG)), "a long answer")

    started = time.monotonic()
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    connection.request("GET", "/events")
    response = connection.getresponse()
    first = response.read1()
    check(first == b"data: 0\n\n" and time.monotonic() - started < 0.35, "events arrive when they happen")
    check(first + response.read() == b"data: 0\n\ndata: 1\n\ndata: 2\n\n", "every event arrives")
    check(ask("GET", "/closing")[1] == b"until I hang up", "an answer that ends when the connection does")
    try:
        ask("GET", "/cut")
        check(False, "a broken answer must not look complete")
    except http.client.IncompleteRead:
        pass

    response, body = ask("GET", "/gone/x")
    check(response.status == 502 and b"did not answer" in body, body)
    response, body = ask("GET", "/slow")
    check(response.status == 504, response.status)


def main():
    behind = ThreadingHTTPServer(("127.0.0.1", BEHIND), Behind)
    threading.Thread(target=behind.serve_forever, daemon=True).start()
    with tempfile.TemporaryFile("w+") as output:
        process = subprocess.Popen(
            [DUCKDB, "-unsigned", "-init", "/dev/null", ":memory:"],
            stdin=subprocess.PIPE,
            stdout=output,
            stderr=subprocess.STDOUT,
            text=True,
        )
        process.stdin.write(f"{SETUP}FROM quackapi_serve({PORT}, block := false, query_timeout_ms := 2000);\n")
        process.stdin.flush()
        try:
            for _ in range(200):
                try:
                    if ask("GET", "/health")[0].status == 200:
                        break
                except OSError:
                    time.sleep(0.05)
            checks()
            print("Mounts: ok")
        except BaseException:
            output.seek(0)
            print(output.read())
            raise
        finally:
            process.stdin.close()
            process.wait(timeout=20)


if __name__ == "__main__":
    main()
