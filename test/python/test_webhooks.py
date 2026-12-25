"""Webhooks in both directions: signatures as four real senders make them, and signed messages that are sent again
until a receiver takes them. Every receiver runs in this process.

Usage: python test/python/test_webhooks.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import base64
import hashlib
import hmac
import json
import sys
import tempfile
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from test_background_jobs import App, free_port

KEY, OLD_KEY = bytes(range(32)), bytes(range(1, 33))
SECRET, OLD_SECRET = ("whsec_" + base64.b64encode(key).decode() for key in (KEY, OLD_KEY))


def sign(key, *parts):
    return hmac.new(key, b"".join(part if isinstance(part, bytes) else part.encode() for part in parts), hashlib.sha256)


def standard(body, key=KEY, at=None, id="msg_1"):
    at = str(int(time.time()) if at is None else at)
    signature = base64.b64encode(sign(key, f"{id}.{at}.", body).digest()).decode()
    return {"webhook-id": id, "webhook-timestamp": at, "webhook-signature": "v1," + signature}


def stripe(body, key=b"whsec_stripe", at=None):
    at = str(int(time.time()) if at is None else at)
    return {"Stripe-Signature": f"t={at},v1={sign(key, at + '.', body).hexdigest()},v0=00"}


def github(body, key=b"hub"):
    return {"X-Hub-Signature-256": "sha256=" + sign(key, body).hexdigest()}


def slack(body, key=b"slack", at=None):
    at = str(int(time.time()) if at is None else at)
    return {"X-Slack-Request-Timestamp": at, "X-Slack-Signature": "v0=" + sign(key, f"v0:{at}:", body).hexdigest()}


INCOMING = f"""
CREATE AUTH standard AS HMAC (STYLE standard, SECRET '{SECRET}', PREVIOUS_SECRET '{OLD_SECRET}');
CREATE AUTH stripe AS HMAC (STYLE stripe, SECRET 'whsec_stripe');
CREATE AUTH github AS HMAC (STYLE github, SECRET 'hub');
CREATE AUTH slack AS HMAC (STYLE slack, SECRET 'slack', TOLERANCE '1m');
CREATE TABLE events (sender VARCHAR, id VARCHAR, body VARCHAR, seen TIMESTAMP DEFAULT now()::TIMESTAMP);
CREATE ROUTE standard POST '/standard' REQUIRE standard IDEMPOTENT (header = 'webhook-id', required = true)
  AS INSERT INTO events (sender, id, body) VALUES ($claims_sub, $claims_webhook_id, $body) RETURNING sender, id, seen;
CREATE ROUTE stripe POST '/stripe' REQUIRE stripe AS SELECT $claims_sub AS sender, $body AS body;
CREATE ROUTE github POST '/github' REQUIRE github AS SELECT $claims_sub AS sender, $body AS body;
CREATE ROUTE paid POST '/paid' REQUIRE stripe PARAM shop VARCHAR QUERY 'type' AS
  SELECT $amount::INTEGER AS amount, $body AS body, $shop AS shop, $extra AS extra;
CREATE ROUTE due POST '/due' REQUIRE stripe PARAM amount INTEGER DEFAULT 0 AS SELECT $amount AS amount;
CREATE ROUTE slack POST '/slack' REQUIRE slack AS SELECT $claims_sub AS sender, $command AS command;
CREATE ROUTE github_once POST '/github-once' REQUIRE github
  IDEMPOTENT (header = 'X-Hub-Signature-256', required = true) AS SELECT uuid() AS id;
CREATE ROUTE stripe_once POST '/stripe-once' REQUIRE stripe
  IDEMPOTENT (header = 'Stripe-Signature', required = true) AS SELECT uuid() AS id;
CREATE ROUTE standard_once POST '/standard-once' REQUIRE standard
  IDEMPOTENT (header = 'webhook-signature', required = true) AS SELECT uuid() AS id;
CREATE ROUTE upload POST '/upload' REQUIRE github AS SELECT 1 AS n;
"""


def test_incoming(app):
    body = '{"type": "paid",  "amount": 12, "note": "caf\\u00e9 é"}'.encode()
    now = int(time.time())

    def post(path, headers, sent=body, media="application/json"):
        return app.request("POST", path, sent, {"Content-Type": media, **headers})

    for path, signer in (("/stripe", stripe), ("/github", github), ("/slack", slack), ("/standard", standard)):
        text, media = (
            (b"command=%2Fgo&text=x", "application/x-www-form-urlencoded")
            if path == "/slack"
            else (body, "application/json")
        )
        good = post(path, signer(text), text, media)
        assert good.status == 200 and good.json()[0]["sender"] == path[1:], good
        assert post(path, {}, text, media).status == 401
        assert post(path, signer(text, b"wrong" * 5), text, media).status == 401
        assert post(path, signer(text + b" "), text, media).status == 401
        headers = signer(text)
        for name in headers:
            assert post(path, {**headers, name: ""}, text, media).status == 401
            assert post(path, {**headers, name: "\xff"}, text, media).status == 401
        assert app.request("GET", path, headers=signer(b"")).status == 405
    for path, signer, tolerance in (("/stripe", stripe, 300), ("/slack", slack, 60), ("/standard", standard, 300)):
        for at in (now - tolerance - 5, now + tolerance + 5, 0, "", "1e9", "-1", "9" * 30, f"{now} "):
            assert post(path, signer(body, at=at)).status == 401, (path, at)
        for at in (now - tolerance + 10, now + tolerance - 10):
            headers = {**signer(body, at=at)}
            assert post(path, headers).status in (200, 422), (path, at)
    # Any of several signatures may match, and the secret before the last change still works.
    headers = standard(body, id="msg_2")
    headers["webhook-signature"] = "v1a,xx v1,AAAA " + headers["webhook-signature"]
    assert post("/standard", headers).status == 200
    assert post("/standard", standard(body, OLD_KEY, id="msg_3")).status == 200
    # The dot separates the signed parts.
    assert post("/standard", standard(body, id="a.b")).status == 401

    # A message that is delivered twice is handled once, also when it was signed again.
    first, again = (post("/standard", standard(body, id="msg_twice", at=now - offset)) for offset in (3, 0))
    assert first.body == again.body and again.headers["Idempotent-Replayed"] == "true"
    # Nobody can use up another sender's id without its secret.
    assert post("/standard", standard(body, b"x" * 32, id="msg_9")).status == 401
    assert post("/standard", standard(body, id="msg_9")).status == 200

    # The signature as the key: a repeat stays a repeat however the header is written.
    hub, paid = github(body)["X-Hub-Signature-256"], stripe(body)["Stripe-Signature"]
    signed = {"webhook-id": "msg_list", "webhook-timestamp": str(now)}
    listed = standard(body, id="msg_list", at=now)["webhook-signature"]
    for path, name, more, first, repeats in (
        ("/github-once", "X-Hub-Signature-256", {}, hub, ["sha256=" + hub[7:].upper()]),
        ("/stripe-once", "Stripe-Signature", {}, paid, [paid + ",v1=00", paid + ",x=1", paid.replace(",", ", ")]),
        ("/standard-once", "webhook-signature", signed, listed, ["v1,AAAA " + listed, listed + " v1a,x"]),
    ):
        assert "Idempotent-Replayed" not in post(path, {**more, name: first}).headers
        for repeat in repeats:
            again = post(path, {**more, name: repeat})
            assert again.status == 200 and again.headers["Idempotent-Replayed"] == "true", (path, repeat, again)

    # The signature does not cover the query, so nothing there replaces a signed value. What PARAM ... QUERY names and
    # what the body lacks still come from it.
    forged = post("/paid?amount=1&AMOUNT=2&body=forged&Body=x&type=main&extra=e", stripe(body))
    assert forged.json() == [{"amount": 12, "body": body.decode(), "shop": "main", "extra": "e"}], forged
    assert post("/due?amount=1", stripe(body)).json() == [{"amount": 12}]
    assert post("/due?amount=1", stripe(body), media="text/plain").status == 422
    # The content type is not signed either: one that hides the body does not leave the query to decide.
    assert post("/paid?amount=1&type=main&extra=e", stripe(body), media="text/plain").status == 422
    assert post("/github?body=forged", github(b"a=1"), b"a=1", "application/x-www-form-urlencoded").json() == [
        {"sender": "github", "body": "a=1"}
    ]

    # A multipart body has been taken apart, so nothing can vouch for it, least of all an empty body's signature.
    form = b'--b\r\nContent-Disposition: form-data; name="a"\r\n\r\n1\r\n--b--\r\n'
    for signed in (form, b""):
        assert post("/upload", github(signed), form, "multipart/form-data; boundary=b").status == 401


class Receiver(BaseHTTPRequestHandler):
    messages = {}  # path -> [(headers, body, time)]
    answers = {}  # path -> statuses, the last one for good

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        seen = self.messages.setdefault(self.path, [])
        answers = self.answers.get(self.path, [204])
        seen.append((dict(self.headers), body, time.time()))
        status = answers[min(len(seen), len(answers)) - 1]
        if status == "hang":
            time.sleep(5)
            return
        self.send_response(status)
        if status in (302, 307, 308):
            self.send_header("Location", "/internal")
        self.end_headers()
        if status == 200:
            try:
                self.wfile.write(b"x" * 10_000_000)  # more than anyone needs to read
            except OSError:
                pass

    def do_GET(self):
        if self.path == "/away":
            self.send_response(302)
            self.send_header("Location", f"http://localhost:{self.server.server_port}/drip")
            self.end_headers()
            return
        if self.path == "/bytes":
            self.wfile.write(b"HTTP/1.1 200 OK\r\nX-Bytes: a\xffb\r\nContent-Length: 2\r\n\r\nhi")
            return
        self.send_response(200)
        self.send_header("Content-Length", "100")
        self.end_headers()
        try:
            for _ in range(25):
                self.wfile.write(b"x")
                self.wfile.flush()
                time.sleep(0.2)
        except OSError:
            pass

    def log_message(self, *_):
        pass


def test_calls(app, port):
    """quackapi_get against a server that means no good, and with a header value that a client could have sent."""
    base = f"http://127.0.0.1:{port}"
    rows = app.sql(
        f"SELECT status, decode(body_blob) AS body, headers['X-Bytes'] AS b FROM quackapi_get('{base}/bytes');"
    )
    assert rows == [{"status": 200, "body": "hi", "b": "a?b"}], rows
    started = time.monotonic()
    evil = "MAP {'X-Name': 'a' || chr(13) || chr(10) || 'X-Admin: yes'}"
    row = app.sql(f"SELECT error FROM quackapi_get('{base}/bytes', headers := {evil}, timeout_ms := 3000);")[0]
    assert row["error"] == "Invalid headers" and time.monotonic() - started < 1.5, (row, time.monotonic() - started)


def test_slow_redirect(app, port):
    """A time limit covers the whole call, also when a redirect leads to another server that sends a byte now and then."""
    started = time.monotonic()
    row = app.sql(f"SELECT status, error FROM quackapi_get('http://127.0.0.1:{port}/away', timeout_ms := 1000);")[0]
    assert row["status"] == 0 and row["error"] and time.monotonic() - started < 3, (row, time.monotonic() - started)


def verify(headers, body, key):
    headers = {name.lower(): value for name, value in headers.items()}
    at, id = int(headers["webhook-timestamp"]), headers["webhook-id"]
    assert abs(time.time() - at) < 60
    assert headers["webhook-signature"] == standard(body, key, at, id)["webhook-signature"]
    assert headers["content-type"] == "application/json"
    return id


def settled(app, job, seconds=30):
    deadline = time.monotonic() + seconds
    while True:
        row = app.sql(f"SELECT status, attempts, last_error FROM quackapi_jobs WHERE id = {job};")[0]
        if row["status"] in ("done", "dead"):
            return row
        assert time.monotonic() < deadline, row
        time.sleep(0.02)


def test_outgoing(app, base):
    def send(webhook, payload, url=None):
        extra = f", '{url}'" if url else ""
        return app.sql(f"SELECT quackapi_send_webhook('{webhook}', '{payload}'{extra}) AS job;")[0]["job"]

    payload = '''{"type":"paid","note":"it''s é"}'''
    app.sql(f"CREATE WEBHOOK ok URL '{base}/ok' SECRET '{SECRET}' WITH (queue = fast, {LOCAL});")
    row = settled(app, send("ok", payload))
    assert row["status"] == "done" and row["attempts"] == 1 and not row["last_error"], row
    ((headers, body, _),) = Receiver.messages["/ok"]
    assert json.loads(body) == {"type": "paid", "note": "it's é"}, body
    assert verify(headers, body, KEY).startswith("msg_")

    # Numbers keep every digit.
    app.sql(f"CREATE WEBHOOK exact URL '{base}/exact' SECRET '{SECRET}' WITH (queue = fast, {LOCAL});")
    settled(app, send("exact", '{"n":12345678901234567890.10}'))
    assert Receiver.messages["/exact"][0][1] == b'{"n":12345678901234567890.10}'

    # Sent again until it is accepted: one id, a new time and signature for each attempt.
    Receiver.answers["/flaky"] = [500, 302, 429, 200]
    app.sql(f"CREATE WEBHOOK flaky URL '{base}/flaky' SECRET '{SECRET}' WITH (queue = fast, {LOCAL});")
    assert settled(app, send("flaky", "1"))["attempts"] == 4
    seen = Receiver.messages["/flaky"]
    assert len(seen) == 4 and len({verify(headers, body, KEY) for headers, body, _ in seen}) == 1
    assert "/internal" not in Receiver.messages, "a redirect was followed"

    # Given up: the attempts are used up, or the receiver says that it is gone.
    Receiver.answers["/down"], Receiver.answers["/gone"] = [503], [410]
    for name, attempts, error in (("down", 5, "answered 503"), ("gone", 1, "answered 410")):
        app.sql(f"CREATE WEBHOOK {name} URL '{base}/{name}' SECRET '{SECRET}' WITH (queue = fast, {LOCAL});")
        row = settled(app, send(name, "{}"))
        assert row["status"] == "dead" and row["attempts"] == attempts and error in row["last_error"], row
    app.sql(
        f"CREATE WEBHOOK closed URL 'http://127.0.0.1:{free_port()}/' SECRET '{SECRET}' WITH (queue = fast, {LOCAL});"
    )
    assert "no answer" in settled(app, send("closed", "{}"))["last_error"]
    Receiver.answers["/hang"] = ["hang", 204]
    app.sql(f"CREATE WEBHOOK hang URL '{base}/hang' SECRET '{SECRET}' WITH (queue = fast, timeout = '1s', {LOCAL});")
    assert settled(app, send("hang", "{}"))["attempts"] == 2
    first, second = (at for _, _, at in Receiver.messages["/hang"])
    assert 0.9 < second - first < 4, second - first

    # Addresses that come with the message: each has its own secret, and cannot sign for another.
    app.sql(f"CREATE WEBHOOK customers SECRET '{SECRET}' WITH (queue = fast, {LOCAL});")
    keys = []
    for customer in ("a", "b"):
        url = f"{base}/customer/{customer}"
        assert settled(app, send("customers", "{}", url))["status"] == "done"
        secret = app.sql(f"SELECT quackapi_webhook_secret('customers', '{url}') AS s;")[0]["s"]
        keys.append(base64.b64decode(secret.removeprefix("whsec_")))
        ((headers, body, _),) = Receiver.messages[f"/customer/{customer}"]
        verify(headers, body, keys[-1])
    assert len({KEY, *keys}) == 3

    # Two customers who entered the same address, kept apart by the ID of their endpoint.
    url, keys = f"{base}/shared", []
    for customer in ("a", "b"):
        call = f"'customers', '{url}', '{customer}'"
        job = app.sql(f"SELECT quackapi_send_webhook('customers', '{{}}', '{url}', '{customer}') AS job;")[0]["job"]
        assert settled(app, job)["status"] == "done"
        secret = app.sql(f"SELECT quackapi_webhook_secret({call}) AS s;")[0]["s"]
        keys.append(base64.b64decode(secret.removeprefix("whsec_")))
        headers, body, _ = Receiver.messages["/shared"][-1]
        verify(headers, body, keys[-1])
    assert len(set(keys)) == 2

    # Every attempt can be looked up.
    attempts = app.sql(
        "SELECT attempt, status, error, duration_ms >= 0 AS timed, age(sent_at, make_timestamp(epoch_us(now()))) "
        "< INTERVAL 5 MINUTE AS recent FROM quackapi_webhook_attempts WHERE webhook = 'flaky' ORDER BY attempt;"
    )
    assert [(row["attempt"], row["status"]) for row in attempts] == [(1, 500), (2, 302), (3, 429), (4, 200)], attempts
    assert "answered 500" in attempts[0]["error"] and attempts[3]["error"] is None, attempts
    assert all(row["timed"] and row["recent"] for row in attempts), attempts
    closed = app.sql("SELECT status, error FROM quackapi_webhook_attempts WHERE webhook = 'closed' LIMIT 1;")
    assert closed[0]["status"] is None and "no answer" in closed[0]["error"], closed

    # In a transaction of the caller's own: the message goes out when, and only when, it commits.
    row = """INSERT INTO quackapi_jobs (id, queue, payload, max_attempts, visible_at, created_at, updated_at)
             SELECT 900000{n}, 'fast', '{{"webhook":"ok","payload":{n}}}', 5, t, t, t FROM (SELECT make_timestamp(epoch_us(now())) AS t);"""
    app.sql("BEGIN;" + row.format(n=1) + "ROLLBACK;")
    app.sql("BEGIN;" + row.format(n=2))
    count = len(Receiver.messages["/ok"])
    time.sleep(1.3)
    assert len(Receiver.messages["/ok"]) == count
    app.sql("COMMIT;")
    settled(app, 9000002)
    assert [body for _, body, _ in Receiver.messages["/ok"][count:]] == [b"2"]

    shown = json.dumps([app.sql("FROM quackapi_webhooks();"), app.sql("FROM quackapi_jobs;")]) + app.stderr()
    assert SECRET not in shown and SECRET[6:] not in shown


# Ways to write an address on this machine or its network.
INTERNAL = [
    "http://127.0.0.1:{port}/",
    "http://localhost:{port}/",
    "http://LOCALHOST.:{port}/",
    "http://127.1:{port}/",
    "http://2130706433:{port}/",
    "http://0x7f000001:{port}/",
    "http://0177.0.0.1:{port}/",
    "http://0:{port}/",
    "http://0.0.0.0:{port}/",
    "http://[::1]:{port}/",
    "http://[::]:{port}/",
    "http://[::ffff:127.0.0.1]:{port}/",
    "http://[::ffff:7f00:1]:{port}/",
    "http://[64:ff9b::7f00:1]:{port}/",
    "http://[2002:7f00:1::]:{port}/",
    "http://[fe80::1]:{port}/",
    "http://[fd00:ec2::254]:{port}/",
    "http://169.254.169.254/latest/meta-data/",
    "http://10.0.0.1/",
    "http://172.16.0.1/",
    "http://172.31.255.255/",
    "http://192.168.1.1/",
    "http://100.64.0.1/",
    "http://198.18.0.1/",
    "http://224.0.0.1/",
    "http://255.255.255.255/",
]
MALFORMED = [
    "ftp://example.com/",
    "file:///etc/passwd",
    "//example.com/",
    "http://",
    "http:///path",
    "http://user@example.com/",
    "http://user:pass@example.com/",
    "http://example.com\\@127.0.0.1/",
    "http://example.com#@127.0.0.1/",
    "http://exa mple.com/",
    "http://127.0.0.1%2f@example.com/",
    "http://example.com:0/",
    "http://example.com:99999/",
    "http://example.com:80:80/",
    "http://example.com/\nX-Injected: 1",
    "http://bücher.example/",
    "http://[::1/",
    "http://[fe80::1%25eth0]/",
]


def test_internal_addresses(app, port):
    app.sql(f"CREATE WEBHOOK strangers SECRET '{SECRET}' WITH (queue = fast, allow_http = true);")
    before = sum(map(len, Receiver.messages.values()))
    for pattern in INTERNAL:
        url = pattern.format(port=port)
        if "//0177.0.0.1:" in url and socket.gethostbyname("0177.0.0.1") == "177.0.0.1":
            continue  # macOS reads it as a decimal number, and that address is public
        job = app.sql(f"SELECT quackapi_send_webhook('strangers', '1', '{url}') AS job;")
        assert job, url
        row = settled(app, job[0]["job"])
        refused = "is not a public address" in row["last_error"]
        # A resolver may also not know one of the odd spellings.
        assert row["status"] == "dead" and (refused or "could not look up" in row["last_error"]), (url, row)
        assert row["attempts"] == 1 or not refused, (url, row)
    assert sum(map(len, Receiver.messages.values())) == before
    known = len(app.stderr())
    for url in MALFORMED:
        assert app.sql(f"SELECT quackapi_send_webhook('strangers', '1', '{url}') AS job;") == [], url
        problems = app.stderr()
        assert "a webhook address must" in problems[known:], (url, problems[known:])
        known = len(problems)
    # https only, unless http is allowed.
    app.sql(f"CREATE WEBHOOK safe SECRET '{SECRET}' WITH (queue = fast);")
    assert app.sql("SELECT quackapi_send_webhook('safe', '1', 'http://example.com/') AS job;") == []


def test_crash(start, directory, base):
    """A message that was accepted for sending is sent after a crash, with the same id if it was sent before it."""
    database = Path(directory) / "crash.db"
    setup = f"""CREATE QUEUE fast WITH (max_attempts = 5, visibility_timeout = '2s', backoff_base_seconds = 0);
CREATE WEBHOOK crash URL '{base}/crash' SECRET '{SECRET}' WITH (queue = fast, {LOCAL});"""
    Receiver.answers["/crash"] = ["hang", 204]
    app = start(database, setup)
    job = app.sql("SELECT quackapi_send_webhook('crash', '{}') AS job;")[0]["job"]
    while "/crash" not in Receiver.messages:
        time.sleep(0.01)
    app.kill()
    app = start(database, setup)
    assert settled(app, job)["attempts"] == 2
    ids = [verify(headers, body, KEY) for headers, body, _ in Receiver.messages["/crash"]]
    assert len(ids) == 2 and len(set(ids)) == 1, ids
    # A message for a webhook that does not exist yet is kept.
    app.sql("DROP WEBHOOK crash;")
    app.sql(
        """INSERT INTO quackapi_jobs (id, queue, payload, max_attempts, visible_at, created_at, updated_at)
               SELECT 77, 'fast', '{"webhook":"crash","payload":77}', 5, t, t, t FROM (SELECT make_timestamp(epoch_us(now())) AS t);"""
    )
    time.sleep(1.3)
    assert app.sql("SELECT status, attempts FROM quackapi_jobs WHERE id = 77;") == [
        {"status": "pending", "attempts": 0}
    ]
    app.sql(setup.split("\n")[1])
    assert settled(app, 77)["status"] == "done"
    app.close()


LOCAL = "allow_http = true, allow_private_addresses = true"


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])

    def start(database, setup, options=""):
        return App(binary, extension, database, setup, options)

    receiver = ThreadingHTTPServer(("127.0.0.1", 0), Receiver)
    threading.Thread(target=receiver.serve_forever, daemon=True).start()
    port = receiver.server_address[1]
    base = f"http://127.0.0.1:{port}"
    with tempfile.TemporaryDirectory() as directory:
        app = start(Path(directory) / "in.db", INCOMING)
        test_incoming(app)
        print("ok test_incoming")
        app.sql("CREATE QUEUE fast WITH (max_attempts = 5, visibility_timeout = '5s', backoff_base_seconds = 0);")
        test_outgoing(app, base)
        print("ok test_outgoing")
        test_calls(app, port)
        print("ok test_calls")
        test_slow_redirect(app, port)
        print("ok test_slow_redirect")
        test_internal_addresses(app, port)
        print("ok test_internal_addresses")
        app.close()
        test_crash(start, directory, base)
        print("ok test_crash")


if __name__ == "__main__":
    main()
