"""Check calls to other services: every method, retries, and answers that are passed on while they arrive.

Usage: python test/python/test_fetch.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from test_examples import blocks, check_curls

PORT = 29386
OTHER = 29387
PAUSE = 0.25
GUIDE = Path(__file__).resolve().parents[2] / "docs/guide/call-other-services.md"
SHOP = {
    "openapi": "3.1.0",
    "servers": [{"url": f"http://127.0.0.1:{OTHER}"}],
    "security": [{"key": []}],
    "components": {"securitySchemes": {"key": {"type": "http", "scheme": "bearer"}}},
    "paths": {"/orders/{id}": {"get": {"operationId": "get_order"}}},
}
WORDS = ["Du", "cks", " say", " qu", "ack"]


class Other(BaseHTTPRequestHandler):
    """The service that quackapi calls. It sends its stream slowly."""

    protocol_version = "HTTP/1.1"
    hits = Counter()
    left = Counter()
    lock = threading.Lock()
    now = most = 0

    def log_message(self, *_):
        pass

    def send(self, status, body=b"", **headers):
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def chunk(self, data):
        self.wfile.write(b"%x\r\n%s\r\n" % (len(data), data))
        self.wfile.flush()

    def stream(self):
        self.send_response(200)
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

    def answer(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        path, _, query = self.path.partition("?")
        Other.hits[path] += 1
        if path == "/echo":
            seen = {
                "method": self.command,
                "body": body.decode("latin-1"),
                "type": self.headers.get("Content-Type"),
                "authorization": self.headers.get("Authorization"),
            }
            self.send(200, json.dumps(seen).encode(), X_Method=self.command)
        elif path == "/chat":
            self.stream()
            try:
                for i in range(int(query or len(WORDS))):
                    delta = json.dumps({"delta": WORDS[i % len(WORDS)]}).encode()
                    self.chunk(b": wait\r\nid: %d\r\nevent: delta\r\ndata: %s\r\n\r\n" % (i, delta))
                    time.sleep(PAUSE)
                self.chunk(b"data: [DONE]\n\n")
                self.chunk(b"")
            except OSError:
                Other.left[path] += 1
        elif path == "/v1/chat/completions":
            asked = json.loads(body)
            prompt = [message["content"] for message in asked["messages"]]
            if not asked["stream"] or prompt[-1] != "What do ducks say?":
                self.send(400, b"{}")
                return
            self.stream()
            for word in ("Qu", "ack"):
                self.chunk(b"data: %s\n\n" % json.dumps({"choices": [{"delta": {"content": word}}]}).encode())
                time.sleep(PAUSE)
            self.chunk(b"data: [DONE]\n\n")
            self.chunk(b"")
        elif path == "/orders/1001":
            self.send(200, b'{"customer": "ada"}')
        elif path == "/pieces":
            # Line ends of every kind, in the middle of pieces and characters, bytes that are no text, and no end.
            self.stream()
            for data in (b"\xef\xbb\xbfon", b"e\r", b"\ntw\xc3", b"\xb6\n\nfo", b"ur\rfi\xffve\n", b"six"):
                self.chunk(data)
                time.sleep(0.02)
            self.chunk(b"")
        elif path == "/events":
            self.stream()
            self.chunk(
                b"data:a\ndata: b\ndata\nid: 7\nretry: 5\nunknown: x\n\nid: 8\n\nevent:e\ndata:  c\n\ndata: lost\n"
            )
            self.chunk(b"")
        elif path == "/breaks":
            self.stream()
            self.chunk(b"data: 1\n\n")
            time.sleep(PAUSE)
            self.close_connection = True
        elif path == "/long":
            self.stream()
            try:
                for _ in range(100):
                    self.chunk(b"x" * 100_000)
                self.chunk(b"")
            except OSError:
                Other.left[path] += 1
        elif path == "/busy":  # works the third time
            if Other.hits[path] % 3:
                self.send(503, b"busy")
            else:
                self.send(200, b"data: ok\n\n")
        elif path == "/wait":
            if Other.hits[path] % 2:
                self.send(429, b"", Retry_After="1")
            else:
                self.send(200, b"ok")
        elif path == "/wait-long":
            self.send(429, b"later", Retry_After="3600")
        elif path == "/drops":  # answers the second time
            if Other.hits[path] % 2:
                self.close_connection = True
            else:
                self.send(200, b"ok")
        elif path == "/slow":
            with Other.lock:
                Other.now += 1
                Other.most = max(Other.most, Other.now)
            time.sleep(PAUSE)
            with Other.lock:
                Other.now -= 1
            self.send(200, query.encode())
        elif path == "/hangs":
            time.sleep(20)
        elif path == "/moved":
            self.send(302, b"", Location="/echo")
        else:
            self.send(404, b'{"error": "no such model"}')

    do_GET = do_HEAD = do_OPTIONS = do_POST = do_PUT = do_PATCH = do_DELETE = answer


class OtherServer(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 256


SETUP = f"""
SET threads = 4;
CREATE MACRO other(path) AS 'http://127.0.0.1:{OTHER}' || path;
CREATE TABLE guides (topic VARCHAR, content VARCHAR);
INSERT INTO guides VALUES ('ducks', 'Ducks say quack');
CREATE QUEUE answers;

CREATE ROUTE echo POST '/echo' PARAM method VARCHAR PARAM token VARCHAR DEFAULT NULL AS
  SELECT status, nullif(body, '')::JSON AS seen, headers['X-Method'] AS answered
  FROM (SELECT unnest(r) FROM (SELECT quackapi_fetch($method, other('/echo'), body := $body::VARCHAR,
        headers := MAP {{'Authorization': 'Bearer ' || $token}}) AS r));
CREATE ROUTE chat POST '/chat' FORMAT sse PARAM n INTEGER DEFAULT 5 AS
  SELECT upper(data->>'delta') AS text FROM quackapi_fetch_events('POST', other('/chat?' || $n), $body::VARCHAR)
  WHERE data <> '[DONE]';
CREATE ROUTE asked POST '/asked' FORMAT sse PARAM topic VARCHAR PARAM n INTEGER DEFAULT 5 AS
  SELECT data->>'delta' AS text FROM quackapi_fetch_events('POST', other('/chat?' || $n),
    (SELECT to_json({{prompt: string_agg(content)}}) FROM guides WHERE topic = $topic)) WHERE data <> '[DONE]';
CREATE ROUTE chat_lines POST '/chat-lines' FORMAT ndjson WITH (stream := true) AS
  SELECT data FROM quackapi_fetch_events('POST', other('/chat'), '{{}}') WHERE data <> '[DONE]';
CREATE ROUTE chat_json POST '/chat-json' WITH (stream := true) AS
  SELECT line FROM quackapi_fetch_lines('POST', other('/chat'), '{{}}') WHERE line LIKE 'data: {{%';
CREATE ROUTE refused GET '/refused' FORMAT sse AS
  SELECT CASE WHEN status = 200 AND error IS NULL THEN data
              ELSE quackapi_error(502, 'The model answered ' || status || ': ' || (data->>'error')) END AS text
  FROM quackapi_fetch_events('POST', other('/nothing'), '{{}}');
CREATE ROUTE breaks GET '/breaks' FORMAT sse AS
  SELECT CASE WHEN error IS NULL THEN data ELSE quackapi_error(502, error) END AS text
  FROM quackapi_fetch_events('GET', other('/breaks'));
CREATE ROUTE hangs GET '/hangs' FORMAT sse AS FROM quackapi_fetch_lines('GET', other('/hangs'));
CREATE ROUTE wait_long GET '/wait-long' AS SELECT status FROM quackapi_fetch('GET', other('/wait-long'), retries := 5);
CREATE ROUTE no_one GET '/no-one' AS
  SELECT status FROM quackapi_fetch('GET', 'http://127.0.0.1:1/', retries := 10);
CREATE ROUTE slow GET '/slow' TIMEOUT 30 PARAM n INTEGER DEFAULT 1 PARAM who INTEGER DEFAULT 0 AS
  SELECT count(*) FILTER (body = $who || '-' || i) AS n
  FROM (SELECT i, unnest(quackapi_get(other('/slow?' || $who || '-' || i))) FROM range($n) t(i));
CREATE ROUTE slow_table GET '/slow-table' AS SELECT body FROM quackapi_get(other('/slow?1'));
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS ok;
FROM quackapi_serve({PORT}, block := false, query_timeout_ms := 1000);
"""


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def ask(method, path, body=None):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=30)
    connection.request(method, path, None if body is None else json.dumps(body), {"Content-Type": "application/json"})
    return connection.getresponse()


def pieces(method, path, body=None):
    """The parts of a streamed answer and when each came."""
    response = ask(method, path, body)
    check(response.status == 200, (path, response.status))
    result = []
    while piece := response.read1(1 << 16):
        result.append((time.monotonic(), piece))
    return result


def arrives_slowly(path, body, count):
    parts = pieces("POST", path, body)
    took = parts[-1][0] - parts[0][0]
    check(len(parts) >= count and took > PAUSE * (count - 2), f"{path}: {len(parts)} parts in {took:.2f} s: {parts}")
    return b"".join(part for _, part in parts).decode()


def wait_for(condition, message):
    for _ in range(50):
        if condition():
            return
        time.sleep(0.1)
    raise AssertionError(message)


class Shell:
    """Runs SQL in one process and gives back rows."""

    def __init__(self, binary, extension):
        self.command = [binary, "-unsigned", "-no-agent", "-init", "/dev/null", "-json"]
        self.load = f"LOAD '{extension}';\n"

    def run(self, sql):
        ran = subprocess.run(self.command, input=self.load + sql, capture_output=True, text=True, timeout=60)
        return ran.stdout, ran.stderr

    def rows(self, sql):
        out, problem = self.run(sql)
        check(not problem, f"{sql}\n{problem}")
        return json.loads(out or "[]")

    def problem(self, sql):
        return self.run(sql)[1]


def check_calls(shell):
    url = f"http://127.0.0.1:{OTHER}"

    # Lines and events as the standard cuts them.
    rows = shell.rows(f"FROM quackapi_fetch_lines('GET', '{url}/pieces');")
    check([row["line"] for row in rows] == ["one", "twö", "", "four", "fi?ve", "six"], rows)
    check(all(row["status"] == 200 and row["error"] is None for row in rows), rows)
    rows = shell.rows(f"FROM quackapi_fetch_events('GET', '{url}/events');")
    check([(row["data"], row["event"], row["id"]) for row in rows] == [("a\nb\n", None, "7"), (" c", "e", None)], rows)

    # What goes wrong is a row.
    rows = shell.rows(f"FROM quackapi_fetch_events('GET', '{url}/breaks');")
    check(
        [(row["data"], row["status"], row["error"] is None) for row in rows] == [("1", 200, True), (None, 200, False)],
        rows,
    )
    rows = shell.rows(f"FROM quackapi_fetch_events('GET', '{url}/nothing');")
    check([(row["data"], row["status"]) for row in rows] == [('{"error": "no such model"}', 404)], rows)
    rows = shell.rows("FROM quackapi_fetch_lines('GET', 'http://127.0.0.1:1/');")
    check(len(rows) == 1 and rows[0]["status"] == 0 and rows[0]["error"], rows)
    rows = shell.rows(f"SET quackapi_max_response_bytes = 100000; FROM quackapi_fetch_lines('GET', '{url}/long');")
    check([row["error"] for row in rows] == ["a line exceeds quackapi_max_response_bytes"], rows)
    rows = shell.rows(f"FROM quackapi_fetch_events('GET', '{url}/hangs', timeout_ms := 300);")
    check(len(rows) == 1 and rows[0]["error"], rows)
    check(
        "reads http:// addresses only" in shell.problem("FROM quackapi_fetch_lines('GET', 'https://a.example/');"),
        "https",
    )

    # The other side is let go as soon as the query has enough.
    rows = shell.rows(f"FROM quackapi_fetch_events('GET', '{url}/chat?1000') LIMIT 2;")
    check(len(rows) == 2, rows)
    wait_for(lambda: Other.left["/chat"] == 1, "LIMIT left the connection open")

    # Arguments from a table: one call for each row.
    before = Other.hits["/events"]
    rows = shell.rows(
        f"SELECT t.i, e.data FROM (VALUES (1, '{url}/events'), (2, '{url}/events?2')) t(i, url), "
        "quackapi_fetch_events('GET', t.url) e ORDER BY i, data;"
    )
    check([row["i"] for row in rows] == [1, 1, 2, 2] and Other.hits["/events"] == before + 2, rows)

    # Tries again, for as long as it is asked to and allowed to.
    def status(call):
        Other.hits.clear()
        started = time.monotonic()
        rows = shell.rows(f"SELECT status FROM {call};")
        return rows[0]["status"], sum(Other.hits.values()), time.monotonic() - started

    check(status(f"quackapi_fetch('GET', '{url}/busy')")[:2] == (503, 1), "no retry unless asked")
    check(status(f"quackapi_fetch('GET', '{url}/busy', retries := 1)")[:2] == (503, 2), "one retry")
    check(status(f"quackapi_get('{url}/busy', retries := 5)")[:2] == (200, 3), "until it works")
    check(status(f"quackapi_fetch_events('GET', '{url}/busy', retries := 5)")[:2] == (200, 3), "events")
    answer, hits, took = status(f"quackapi_fetch('PUT', '{url}/wait', '1', retries := 5)")
    check((answer, hits) == (200, 2) and took > 1, (answer, hits, took))
    check(status(f"quackapi_fetch('DELETE', '{url}/drops', retries := 5)")[:2] == (200, 2), "a dropped connection")
    check(status(f"quackapi_fetch('GET', '{url}/nothing', retries := 5)")[:2] == (404, 1), "404 stays 404")
    answer, hits, took = status(f"quackapi_fetch('GET', '{url}/wait-long', retries := 5, timeout_ms := 5000)")
    check((answer, hits) == (429, 1) and took < 4, "a pause past the deadline is not begun")
    keyed = "headers := MAP {'Idempotency-Key': '1'}"
    check(status(f"quackapi_fetch('POST', '{url}/busy', '1', {keyed}, retries := 5)")[:2] == (200, 3), "with a key")
    check(status(f"quackapi_post('{url}/busy', '1', retries := 5, retry_unsafe := true)")[:2] == (200, 3), "unsafe")
    Other.hits.clear()
    for call in (
        "quackapi_fetch('POST', ",
        "quackapi_fetch('PATCH', ",
        "quackapi_post(",
        "quackapi_fetch_lines('POST', ",
    ):
        check("can do the work twice" in shell.problem(f"FROM {call}'{url}/busy', '1', retries := 5);"), call)
    check(not Other.hits, "a refused call was sent")

    # Nothing inside for an address that comes from a user, also not by a redirect.
    for name in ("127.0.0.1", "localhost", "[::1]", "2130706433", "[::ffff:127.0.0.1]"):
        for function in ("quackapi_fetch", "quackapi_fetch_lines"):
            rows = shell.rows(
                f"SELECT status, error FROM {function}('GET', 'http://{name}:{OTHER}/echo', public_only := true);"
            )
            check(rows[0]["status"] in (0, None) and "is not a public address" in rows[0]["error"], (name, rows))
    check(not Other.hits, "public_only reached this computer")


def check_routes():
    for method in ("GET", "HEAD", "OPTIONS", "POST", "PUT", "PATCH", "DELETE"):
        answer = json.loads(ask("POST", f"/echo?method={method}&token=t", {"a": 1}).read())
        check(isinstance(answer, list), answer)
        answer = answer[0]
        check(answer["status"] == 200 and answer["answered"] == method, answer)
        if method != "HEAD":
            check(answer["seen"]["method"] == method and json.loads(answer["seen"]["body"]) == {"a": 1}, answer)
            check(answer["seen"]["type"] == "application/json", answer)
            check(answer["seen"]["authorization"] == "Bearer t", answer)
    answer = json.loads(ask("POST", "/echo?method=PUT", {}).read())[0]
    check(answer["seen"]["authorization"] is None, "a header without a value was sent")

    # Each part leaves as it arrives, in every format, also when the whole takes longer than query_timeout_ms.
    text = arrives_slowly("/chat", {"q": 1}, len(WORDS))
    check(re.findall(r'"text":"(.*?)"', text) == [word.upper() for word in WORDS], text)
    text = arrives_slowly("/asked?topic=ducks", {}, len(WORDS))
    check(text.count("data:") == len(WORDS), text)
    text = arrives_slowly("/chat-lines", {}, len(WORDS))
    check(len([json.loads(line) for line in text.splitlines()]) == len(WORDS), text)
    text = arrives_slowly("/chat-json", {}, len(WORDS))
    check(len(json.loads(text)) == len(WORDS), text)
    text = arrives_slowly("/chat", {"n": 10}, 10)
    check(text.count("data:") == 10, text)

    # A failure before the first part has a status of its own; after it, the answer breaks off.
    response = ask("GET", "/refused")
    check(response.status == 502 and b"The model answered 404: no such model" in response.read(), response.status)
    try:
        body = ask("GET", "/breaks").read()
        raise AssertionError(f"a broken answer looked complete: {body}")
    except http.client.IncompleteRead as broken:
        check(b'"text":"1"' in broken.partial, broken.partial)

    # The request's own deadline wins over any wait.
    for path, status in (("/hangs", 504), ("/wait-long", 200), ("/no-one", 200)):
        started = time.monotonic()
        response = ask("GET", path)
        response.read()
        took = time.monotonic() - started
        check(response.status == status and took < 1.6, (path, response.status, took))

    # A client that leaves ends the call.
    for path, body in (("/chat", {"n": 1000}), ("/asked?topic=ducks", {"n": 1000})):
        before = Other.left["/chat"]
        response = ask("POST", path, body)
        response.read1(100)
        response.close()
        wait_for(lambda: Other.left["/chat"] > before, f"{path} goes on without its client")

    # Streams hold no worker and no thread of DuckDB.
    results = []

    def one():
        results.append(pieces("POST", "/chat", {}))

    threads = [threading.Thread(target=one) for _ in range(100)]
    for thread in threads:
        thread.start()
    time.sleep(PAUSE)
    started = time.monotonic()
    check(ask("GET", "/plain").read() == b'[{"ok":1}]', "plain")
    check(time.monotonic() - started < 1, "streams held up another request")
    for thread in threads:
        thread.join()
    check(len(results) == 100, len(results))
    for parts in results:
        check(b"".join(part for _, part in parts).count(b"data:") == len(WORDS), parts)
        check(parts[-1][0] - parts[0][0] > PAUSE * 2, "a stream came in one piece")


def cpu_seconds(process):
    fields = Path(f"/proc/{process.pid}/stat").read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def check_many_calls(server):
    def slow(n, who=0):
        started = time.monotonic()
        response = ask("GET", f"/slow?n={n}&who={who}")
        body = response.read()
        check(response.status == 200 and json.loads(body) == [{"n": n}], (n, response.status, body))
        return time.monotonic() - started

    # All of them wait at the same time, up to a limit.
    took = slow(50)
    check(took < PAUSE * 3, f"50 calls took {took:.2f} s")
    Other.most = 0
    slow(300)
    check(50 < Other.most <= 65, f"{Other.most} calls of one request at once")

    # A request with many calls leaves room for others, and nothing is lost when there are more than threads.
    crowd = [threading.Thread(target=slow, args=(300, who)) for who in range(1, 11)]
    Other.most = 0
    for thread in crowd:
        thread.start()
    time.sleep(PAUSE)
    took = max(slow(1), slow(1))
    check(took < PAUSE * 6, f"one call took {took:.2f} s beside requests with many")
    for thread in crowd:
        thread.join()
    check(Other.most <= 512 + len(crowd) + 1, f"{Other.most} calls at once")

    # Waiting is free, in both forms.
    if sys.platform == "linux":
        for path in ("/slow", "/slow-table", "/slow?n=10"):
            ask("GET", path).read()
            before = cpu_seconds(server)
            for _ in range(8):
                check(ask("GET", path).status == 200, path)
            used = cpu_seconds(server) - before
            check(used < PAUSE * 8 / 4, f"{path} used {used:.2f} s of CPU while it waited {PAUSE * 8} s")


def check_guide(binary, extension):
    """Runs the SQL of the guide, and compares what its curl commands print."""
    page = GUIDE.read_text()
    sql = "\n".join(block for block in blocks(page, "sql") if "…" not in block)
    sql = sql.replace("http://127.0.0.1:9000", f"http://127.0.0.1:{OTHER}")
    with tempfile.TemporaryDirectory() as folder:
        problems = Path(folder, "problems")
        Path(folder, "shop.json").write_text(json.dumps(SHOP))
        with problems.open("w") as log:
            server = subprocess.Popen(
                [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,
                stderr=log,
                cwd=folder,
                env={**os.environ, "CUSTOMERS_KEY": "c", "SHOP_KEY": "s"},
                text=True,
            )
        try:
            server.stdin.write(
                f"LOAD '{extension}'; CREATE TABLE notes (content VARCHAR); INSERT INTO notes VALUES ('Ducks quack');\n"
                f"{sql}\nFROM quackapi_serve({PORT}, block := false, access_log := false, http_client := 'httplib');\n"
            )
            server.stdin.flush()
            for _ in range(100):
                try:
                    ask("GET", "/healthz").read()
                    break
                except ConnectionError:
                    time.sleep(0.1)
            check("Error" not in problems.read_text(), problems.read_text())
            check_curls(page, f"http://127.0.0.1:{PORT}")
            Other.hits.clear()
            answer = ask("GET", "/shipping/1001").read()
            check(answer == b'{"order":{"customer":"ada"}}' and Other.hits["/orders/1001"] == 1, (answer, Other.hits))
        finally:
            server.kill()
            server.wait()


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    other = OtherServer(("127.0.0.1", OTHER), Other)
    threading.Thread(target=other.serve_forever, daemon=True).start()
    check_calls(Shell(binary, extension))
    check_guide(binary, extension)
    server = subprocess.Popen(
        [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    problems = []
    threading.Thread(target=lambda: problems.extend(server.stderr), daemon=True).start()
    try:
        server.stdin.write(f"LOAD '{extension}';\n{SETUP}")
        server.stdin.flush()
        for _ in range(100):
            try:
                ask("GET", "/plain").read()
                break
            except ConnectionError:
                time.sleep(0.1)
        check_routes()
        check_many_calls(server)

        # Stopping the server ends the open streams and their calls.
        before = Other.left["/chat"]
        response = ask("POST", "/chat", {"n": 1000})
        response.read1(100)
        started = time.monotonic()
        server.stdin.write(".quit\n")
        server.stdin.flush()
        server.wait(timeout=20)
        check(time.monotonic() - started < 10, "an open stream held up the end")
        wait_for(lambda: Other.left["/chat"] > before, "a call outlived its server")
        check(not any("INTERNAL" in line or "FATAL" in line for line in problems), problems[-5:])
    except BaseException:
        print("".join(line for line in problems if '"access"' not in line)[-3000:])
        raise
    finally:
        server.kill()
        server.wait()
    print("Calls to other services: ok")


if __name__ == "__main__":
    main()
