"""Run a real server under mixed load for as long as you like, and check that nothing hangs, dies or lies.

Usage: python test/soak/soak.py DUCKDB_BINARY QUACKAPI_EXTENSION [--seconds 600] [--round 60] [--clients 40]
                                [--kill] [--out samples.csv]

The time is split into rounds. In a round every client sends requests of all kinds and checks each answer; some
clients vanish halfway through. Then the clients pause, the database is compared with what they were promised, the
tables are emptied, and memory, open files and threads are written down. Because every round ends in the same state,
a number that keeps rising from round to round is a leak. That is for the reader to see: no number fails the run.
With --kill the process is killed at the end of each round, in the middle of the writes, and started again on the same
file.
"""

import argparse
import base64
import collections
import hashlib
import hmac
import http.client
import json
import os
import random
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

JWT_SECRET = "a-secret-of-at-least-32-random-bytes"
WEBHOOK_SECRET = "whsec_" + base64.b64encode(bytes(range(32))).decode()
ITEMS, COUNTERS, STREAM_ROWS = 1000, 16, 20000
JSON = {"Content-Type": "application/json"}

TABLES = f"""
CREATE TABLE IF NOT EXISTS items AS SELECT i::INTEGER AS id, 'item ' || i AS name FROM range({ITEMS}) t(i);
CREATE TABLE IF NOT EXISTS counters AS SELECT i::INTEGER AS id, 0::BIGINT AS n FROM range({COUNTERS}) t(i);
CREATE TABLE IF NOT EXISTS orders (id VARCHAR PRIMARY KEY, note VARCHAR);
CREATE TABLE IF NOT EXISTS payments (key VARCHAR, amount INTEGER);
CREATE TABLE IF NOT EXISTS job_runs (key VARCHAR, n INTEGER);
CREATE SEQUENCE IF NOT EXISTS event_ids;
CREATE TABLE IF NOT EXISTS events (id BIGINT DEFAULT nextval('event_ids'), body VARCHAR);
"""

ROUTES = f"""
CREATE AUTH people AS JWT (SECRET '{JWT_SECRET}', TENANT_CLAIM 'org');
CREATE AUTH keys AS API_KEY;
FROM quackapi_add_api_key('keys', 'soak-key', 'soak');
CREATE ROUTE item GET '/items/:id' AS SELECT id, name FROM items WHERE id = $id::INTEGER;
CREATE ROUTE page GET '/items' PARAM size INTEGER DEFAULT 10 LE 1000 AS
  SELECT id, name FROM items ORDER BY id LIMIT $size;
CREATE ROUTE count POST '/counters/:id' AS
  UPDATE counters SET n = n + 1 WHERE id = $id::INTEGER RETURNING n;
CREATE ROUTE add_order POST '/orders' STATUS 201 AS
  INSERT INTO orders VALUES ($id, $note) RETURNING id;
CREATE ROUTE order_count GET '/orders/count' CACHE AS SELECT count(*) AS n FROM orders;
CREATE ROUTE pay POST '/payments' STATUS 201 REQUIRE keys IDEMPOTENT (required = true) AS
  INSERT INTO payments VALUES ($key, $amount::INTEGER) RETURNING key, amount, uuid()::VARCHAR AS receipt;
CREATE ROUTE upload POST '/upload' PARAM file UPLOAD AS
  SELECT ($file).size AS size, sha256(($file).content) AS hash;
CREATE ROUTE rows GET '/rows' FORMAT csv WITH (stream := true) AS
  SELECT i, i * 7 AS seven FROM range({STREAM_ROWS}) t(i);
CREATE ROUTE slow GET '/slow' AS
  SELECT count(*) AS n FROM range(3000) a(i), range(20000) b(j) WHERE (i * j) % 7 = 3;
CREATE ROUTE job POST '/jobs-run' ASYNC (keep = '20s') AS
  INSERT INTO job_runs VALUES ($key, $n::INTEGER) RETURNING key, n * 2 AS doubled;
CREATE ROUTE changing GET '/changing' AS SELECT 0 AS version, 'v0' AS name;
CREATE ROUTE nested GET '/nested/:n' AS
  SELECT quackapi_selfdispatch('SELECT ' || $n::INTEGER || ' + 1 AS n')::VARCHAR AS receipt;
CREATE ROUTE mine GET '/mine' REQUIRE people AS SELECT owner, count(*) AS n FROM notes GROUP BY owner;
CREATE ROUTE add_note POST '/mine' REQUIRE people AS INSERT INTO notes VALUES ($claims_org) RETURNING owner;
CREATE ROUTE notify POST '/notify' AS
  SELECT quackapi_send_webhook('receiver', json_object('key', $key)::VARCHAR) AS id;
CREATE STREAM events GET '/events' WITH (interval='100ms') AS
  SELECT id, body FROM events WHERE id > coalesce($last_id::BIGINT, 0) ORDER BY id;
CREATE STREAM echo WS '/echo' AS SELECT upper($message) AS said;
CREATE GRAPHQL FOR TABLE items;
"""


def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def token(org):
    head = b64(b'{"alg":"HS256","typ":"JWT"}') + "." + b64(json.dumps({"sub": org + "-user", "org": org}).encode())
    return head + "." + b64(hmac.new(JWT_SECRET.encode(), head.encode(), hashlib.sha256).digest())


class Receiver(BaseHTTPRequestHandler):
    """Takes webhooks, and refuses one in ten, once, so that it is sent again."""

    protocol_version = "HTTP/1.1"
    got = set()
    refused = set()

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        key = json.loads(body)["key"]
        accept = key in self.refused or random.random() > 0.1
        (self.got if accept else self.refused).add(key)
        self.send_response(204 if accept else 500)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):
        pass


class Server:
    """A duckdb process that serves and takes SQL on its standard input."""

    def __init__(self, binary, extension, folder, webhook_port):
        self.binary, self.extension, self.folder, self.webhook_port = binary, extension, folder, webhook_port
        self.lock = threading.Lock()
        self.port = 0
        self.start()

    def start(self):
        if not self.port:
            with socket.socket() as probe:
                probe.bind(("127.0.0.1", 0))
                self.port = probe.getsockname()[1]
        self.errors = open(self.folder / "stderr.txt", "a")
        self.process = subprocess.Popen(
            [self.binary, "-unsigned", "-no-agent", "-init", "/dev/null", str(self.folder / "soak.db")],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=self.errors,
            text=True,
        )
        self.sql(".mode json")
        self.sql(f"LOAD '{self.extension}'; SET memory_limit = '1GB'; {TABLES}")
        for org in ("acme", "globex"):
            self.sql(f"ATTACH '{self.folder / org}.db' AS tenant_{org};")
            self.sql(f"CREATE TABLE IF NOT EXISTS tenant_{org}.notes (owner VARCHAR);")
        # The table of a tenant's route must exist in the shared database too, where the route is checked.
        self.sql("CREATE TABLE IF NOT EXISTS notes (owner VARCHAR);")
        self.sql(ROUTES)
        self.sql(
            f"CREATE WEBHOOK receiver URL 'http://127.0.0.1:{self.webhook_port}/in' SECRET '{WEBHOOK_SECRET}' "
            "WITH (allow_http=true, allow_private_addresses=true);"
        )
        answer = self.sql(
            f"FROM quackapi_serve({self.port}, access_log := false, http_client := 'httplib', "
            "cancel_on_disconnect := true);"
        )
        deadline = time.monotonic() + 60
        while True:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=1).close()
                return
            except OSError:
                if self.process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError(f"the server did not start: {answer}") from None
                time.sleep(0.05)

    def sql(self, text):
        """What the statements print. Raises when the process is gone."""
        marker = "done " + uuid.uuid4().hex
        with self.lock:
            self.process.stdin.write(f"{text}\n.print {marker}\n")
            self.process.stdin.flush()
            lines = []
            while (line := self.process.stdout.readline()).strip() != marker:
                if not line:
                    raise RuntimeError(f"the server is gone, exit code {self.process.wait()}")
                lines.append(line)
        return "".join(lines)

    def rows(self, query):
        out = self.sql(query)
        return json.loads(out[out.index("[") :]) if "[" in out else []

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.wait()

    def size(self):
        """Memory in MiB, open files and threads of the process."""
        status = Path(f"/proc/{self.process.pid}/status").read_text()
        memory = int(re.search(r"VmRSS:\s+(\d+)", status).group(1)) / 1024
        threads = int(re.search(r"Threads:\s+(\d+)", status).group(1))
        return round(memory, 1), len(os.listdir(f"/proc/{self.process.pid}/fd")), threads


class Load:
    """Everything the clients were promised, and everything that was wrong."""

    def __init__(self, server, clients):
        self.server, self.clients = server, clients
        self.lock = threading.Lock()
        self.problems = []
        self.reset()

    def reset(self):
        self.times = collections.defaultdict(list)
        self.statuses = collections.Counter()
        self.orders, self.payments, self.jobs, self.webhooks = set(), {}, set(), set()
        self.counted, self.maybe_counted = collections.Counter(), collections.Counter()
        self.killing = False
        self.stopping = threading.Event()

    def problem(self, text):
        if not self.killing:
            with self.lock:
                self.problems.append(text)
                print("PROBLEM", time.strftime("%H:%M:%S"), text[:600], flush=True)

    def run_round(self, seconds, kill):
        self.reset()
        threads = [threading.Thread(target=Client(self, seed).run) for seed in range(self.clients)]
        for thread in threads:
            thread.start()
        end = time.monotonic() + seconds
        version = 0
        while time.monotonic() < end and self.server.process.poll() is None:
            version += 1
            self.server.sql(
                f"CREATE OR REPLACE ROUTE changing GET '/changing' AS SELECT {version} AS version, "
                f"'v{version}' AS name;"
            )
            self.server.sql(f"INSERT INTO events (body) SELECT 'e' || i FROM range({version % 4}) t(i);")
            if version % 10 == 0:
                self.server.sql("CREATE OR REPLACE ROUTE passing GET '/passing' AS SELECT 1 AS n; DROP ROUTE passing;")
            time.sleep(0.1)
        if kill:
            self.killing = True
            self.server.kill()
        self.stopping.set()
        for thread in threads:
            thread.join(60)
        if any(thread.is_alive() for thread in threads):
            self.killing = False
            self.problem("a client hung for 60 seconds after the end of the round")


class Vanished(Exception):
    pass


class Client:
    def __init__(self, load, seed):
        self.load, self.random = load, random.Random(f"{seed} {time.time_ns()}")
        self.connection = None
        self.kinds = [
            *[self.read_item] * 12,
            *[self.read_page] * 4,
            *[self.count] * 6,
            *[self.order] * 8,
            *[self.cached] * 5,
            *[self.pay] * 4,
            *[self.upload] * 3,
            *[self.rows] * 2,
            *[self.events] * 1,
            *[self.echo] * 2,
            *[self.job] * 2,
            *[self.webhook] * 1,
            *[self.changing] * 4,
            *[self.nested] * 3,
            *[self.tenant] * 4,
            *[self.graphql] * 2,
            *[self.bad] * 3,
            *[self.vanish] * 4,
        ]

    def run(self):
        while not self.load.stopping.is_set():
            kind = self.random.choice(self.kinds)
            started = time.monotonic()
            try:
                kind()
            except Vanished:
                pass
            except (OSError, http.client.HTTPException) as error:
                self.close()
                if not self.load.killing:
                    self.load.problem(f"{kind.__name__}: {error!r} after {time.monotonic() - started:.1f} s")
                    time.sleep(0.2)
            except Exception as error:  # noqa: BLE001 - a wrong answer can fail to parse in any way
                self.close()
                self.load.problem(f"{kind.__name__}: {type(error).__name__}: {error}")
            else:
                self.load.times[kind.__name__].append(time.monotonic() - started)
        self.close()

    def close(self):
        if self.connection:
            self.connection.close()
            self.connection = None

    def ask(self, method, path, body=None, headers=None, expect=(200,)):
        if not self.connection:
            self.connection = http.client.HTTPConnection("127.0.0.1", self.load.server.port, timeout=45)
        if isinstance(body, dict):
            body, headers = json.dumps(body), {**JSON, **(headers or {})}
        self.connection.request(method, path, body, headers or {})
        response = self.connection.getresponse()
        data = response.read()
        self.load.statuses[response.status] += 1
        if response.status not in expect:
            raise AssertionError(f"{method} {path} answered {response.status} {data[:300]!r}")
        self.status, self.headers = response.status, response.headers
        return data

    def json(self, *args, **more):
        return json.loads(self.ask(*args, **more))

    def check(self, got, wanted, what):
        if got != wanted:
            raise AssertionError(f"{what}: got {str(got)[:300]}, wanted {str(wanted)[:300]}")

    def read_item(self):
        id = self.random.randrange(ITEMS)
        self.check(self.json("GET", f"/items/{id}"), [{"id": id, "name": f"item {id}"}], "item")

    def read_page(self):
        size = self.random.choice((1, 10, 100, 1000))
        got = self.json("GET", f"/items?size={size}")
        self.check(got, [{"id": i, "name": f"item {i}"} for i in range(size)], "page")

    def count(self):
        id = self.random.randrange(COUNTERS)
        self.load.maybe_counted[id] += 0
        try:
            self.ask("POST", f"/counters/{id}", {}, expect=(200, 409))
        except OSError:
            with self.load.lock:
                self.load.maybe_counted[id] += 1
            raise
        if self.status == 200:
            with self.load.lock:
                self.load.counted[id] += 1

    def order(self):
        id = uuid.uuid4().hex
        note = "n" * self.random.choice((3, 30, 3000))
        self.check(self.json("POST", "/orders", {"id": id, "note": note}, expect=(201,)), [{"id": id}], "order")
        with self.load.lock:
            self.load.orders.add(id)

    def cached(self):
        """An answer from the cache is never older than the last write that this client saw finish."""
        before = self.json("GET", "/orders/count")[0]["n"]
        self.order()
        after = self.json("GET", "/orders/count")[0]["n"]
        if after <= before:
            raise AssertionError(f"cached count went from {before} to {after} after an insert")

    def pay(self):
        key = uuid.uuid4().hex
        body = {"key": key, "amount": self.random.randrange(1000)}
        headers = {"X-API-Key": "soak-key", "Idempotency-Key": key}
        first = self.json("POST", "/payments", body, headers, expect=(201, 409))
        if self.status == 409:
            return
        with self.load.lock:
            self.load.payments[key] = body["amount"]
        self.check(self.json("POST", "/payments", body, headers, expect=(201,)), first, "repeated payment")
        self.check(self.headers.get("Idempotent-Replayed"), "true", "repeated payment")

    def upload(self):
        data = self.random.randbytes(self.random.choice((0, 10, 5000, 300000, 3000000)))
        body = (
            b'--soak\r\nContent-Disposition: form-data; name="file"; filename="a.bin"\r\n'
            b"Content-Type: application/octet-stream\r\n\r\n" + data + b"\r\n--soak--\r\n"
        )
        got = self.json("POST", "/upload", body, {"Content-Type": "multipart/form-data; boundary=soak"})
        self.check(got, [{"size": len(data), "hash": hashlib.sha256(data).hexdigest()}], "upload")

    def rows(self):
        lines = self.ask("GET", "/rows").decode().splitlines()
        self.check(len(lines), STREAM_ROWS + 1, "streamed rows")
        for i in (0, 1, STREAM_ROWS // 2, STREAM_ROWS - 1):
            self.check(lines[i + 1], f"{i},{i * 7}", "streamed row")

    def raw(self, data):
        client = socket.create_connection(("127.0.0.1", self.load.server.port), timeout=45)
        client.sendall(data)
        return client

    def events(self):
        """Every event once, in order, for a second."""
        with self.raw(b"GET /events HTTP/1.1\r\nHost: x\r\n\r\n") as client:
            client.settimeout(1)
            got, end = b"", time.monotonic() + 1
            while time.monotonic() < end:
                try:
                    chunk = client.recv(65536)
                except TimeoutError:
                    break
                if not chunk:
                    break
                got += chunk
        if not got.startswith(b"HTTP/1.1 200"):
            raise AssertionError(f"events: {got[:300]!r}")
        ids = [int(id) for id in re.findall(rb"\nid: (\d+)\n", got.replace(b"\r", b""))]
        if ids and ids != list(range(ids[0], ids[0] + len(ids))):
            raise AssertionError(f"events out of order or missing: {ids[:50]}")

    def echo(self):
        with self.raw(
            b"GET /echo HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            b"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + base64.b64encode(os.urandom(16)) + b"\r\n\r\n"
        ) as client:
            stream = client.makefile("rb")
            line = stream.readline()
            if b" 101 " not in line:
                raise AssertionError(f"websocket: {line!r}")
            while stream.readline().strip():
                pass
            for _ in range(self.random.randrange(1, 5)):
                word = uuid.uuid4().hex.encode()
                mask = os.urandom(4)
                client.sendall(
                    bytes([0x81, 0x80 | len(word)]) + mask + bytes(c ^ mask[i % 4] for i, c in enumerate(word))
                )
                kind, length = stream.read(2)
                self.check(kind, 0x81, "websocket frame")
                self.check(json.loads(stream.read(length)), {"said": word.decode().upper()}, "websocket echo")
            if self.random.random() < 0.7:
                client.sendall(b"\x88\x82" + b"\0\0\0\0" + b"\x03\xe8")
                stream.read(2)

    def job(self):
        key = uuid.uuid4().hex
        n = self.random.randrange(1000)
        made = self.json("POST", "/jobs-run", {"key": key, "n": n}, expect=(202,))
        with self.load.lock:
            self.load.jobs.add(key)
        end = time.monotonic() + 45
        while not self.load.stopping.is_set():
            state = self.json("GET", made["status_url"], expect=(200, 202))
            if state["status"] == "done":
                self.check(state["result"], [{"key": key, "doubled": n * 2}], "job result")
                return
            if state["status"] == "failed" or time.monotonic() > end:
                raise AssertionError(f"job: {state}")
            time.sleep(0.05)

    def webhook(self):
        key = uuid.uuid4().hex
        self.ask("POST", "/notify", {"key": key})
        with self.load.lock:
            self.load.webhooks.add(key)

    def changing(self):
        row = self.json("GET", "/changing")[0]
        self.check(row["name"], f"v{row['version']}", "replaced route")

    def nested(self):
        n = self.random.randrange(1000)
        receipt = self.json("GET", f"/nested/{n}")[0]["receipt"]
        if str(n + 1) not in receipt:
            raise AssertionError(f"nested: {receipt}")

    def tenant(self):
        org = self.random.choice(("acme", "globex"))
        headers = {"Authorization": "Bearer " + token(org)}
        if self.random.random() < 0.5:
            self.check(self.json("POST", "/mine", {}, headers), [{"owner": org}], "tenant write")
        got = self.json("GET", "/mine", headers=headers)
        if any(row["owner"] != org for row in got):
            raise AssertionError(f"tenant {org} got {got}")

    def graphql(self):
        id = self.random.randrange(ITEMS)
        body = {"query": f"{{ items(where: {{id: {{eq: {id}}}}}) {{ name }} }}"}
        self.check(self.json("POST", "/graphql", body), {"data": {"items": [{"name": f"item {id}"}]}}, "graphql")

    def bad(self):
        choice = self.random.randrange(5)
        if choice == 0:
            self.ask("GET", "/nothing/" + uuid.uuid4().hex, expect=(404,))
        elif choice == 1:
            self.ask("GET", "/items?size=many", expect=(422,))
        elif choice == 2:
            self.ask("POST", "/orders", b"{not json", JSON, expect=(422,))
        elif choice == 3:
            self.ask("GET", "/mine", expect=(401,))
        else:
            self.ask("POST", "/payments", {"key": "a"}, {"X-API-Key": "wrong-" + uuid.uuid4().hex}, expect=(401,))

    def vanish(self):
        """Leave in the middle of something, politely or with a reset."""
        request = self.random.choice(
            (
                b"GET /ite",
                b"GET /slow HTTP/1.1\r\nHost: x\r\n\r\n",
                b"GET /rows HTTP/1.1\r\nHost: x\r\n\r\n",
                b"GET /events HTTP/1.1\r\nHost: x\r\n\r\n",
                b"GET /items?size=1000 HTTP/1.1\r\nHost: x\r\n\r\n" * 5,
                b"POST /upload HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=soak\r\n"
                b"Content-Length: 2000000\r\n\r\n--soak\r\n" + b"x" * self.random.randrange(100000),
                b"POST /upload HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\nFFFF\r\nabc",
                b"GET /echo HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                b"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n\r\n",
            )
        )
        with self.raw(request) as client:
            time.sleep(self.random.choice((0, 0.01, 0.2)))
            if self.random.random() < 0.5:
                client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))


def verify(load, killed):
    """Compare the database with what the clients were told."""
    server = load.server
    ids = {row["id"] for row in server.rows("SELECT id FROM orders;")}
    if missing := load.orders - ids:
        load.problem(f"{len(missing)} confirmed orders are gone")
    paid = collections.defaultdict(list)
    for row in server.rows("SELECT key, amount FROM payments;"):
        paid[row["key"]].append(row["amount"])
    if twice := [key for key, amounts in paid.items() if len(amounts) > 1]:
        load.problem(f"{len(twice)} payments were made twice")
    if wrong := [key for key, amount in load.payments.items() if paid.get(key) != [amount]]:
        load.problem(f"{len(wrong)} confirmed payments are gone or wrong")
    for row in server.rows("SELECT id, n FROM counters;"):
        least = load.counted[row["id"]]
        most = least + load.maybe_counted[row["id"]] + (load.clients if killed else 0)
        if not least <= row["n"] <= most:
            load.problem(f"counter {row['id']} is {row['n']}, but {least} to {most} requests raised it")
    waiting = "SELECT count(*) AS n FROM quackapi_jobs WHERE queue = 'async' AND status IN ('pending', 'running');"
    end = time.monotonic() + (60 if killed else 30)
    while server.rows(waiting)[0]["n"] and time.monotonic() < end:
        time.sleep(0.2)
    if left := server.rows(waiting)[0]["n"]:
        load.problem(f"{left} jobs still wait {time.monotonic() - end:.0f} s after their time")
    runs = collections.Counter(row["key"] for row in server.rows("SELECT key FROM job_runs;"))
    if lost := load.jobs - set(runs):
        load.problem(f"{len(lost)} accepted jobs never ran")
    if not killed and (twice := [key for key, times in runs.items() if times > 1]):
        load.problem(f"{len(twice)} jobs ran more than once")
    end = time.monotonic() + 100
    while load.webhooks - Receiver.got and time.monotonic() < end:
        time.sleep(0.2)
    if lost := load.webhooks - Receiver.got:
        load.problem(f"{len(lost)} webhooks were not delivered")
    Receiver.got.clear()
    Receiver.refused.clear()
    server.sql(
        "DELETE FROM orders; DELETE FROM payments; DELETE FROM job_runs; DELETE FROM events; "
        "UPDATE counters SET n = 0; DELETE FROM tenant_acme.notes; DELETE FROM tenant_globex.notes; "
        "DELETE FROM quackapi_idempotency_keys; DELETE FROM quackapi_jobs WHERE status IN ('done', 'dead');"
        "CHECKPOINT; FROM quackapi_clear_cache();"
    )


def main():
    options = argparse.ArgumentParser()
    options.add_argument("binary")
    options.add_argument("extension")
    options.add_argument("--seconds", type=float, default=600)
    options.add_argument("--round", type=float, default=60)
    options.add_argument("--clients", type=int, default=40)
    options.add_argument("--kill", action="store_true")
    options.add_argument("--out")
    options.add_argument("--folder", help="keep the database and the server's messages here")
    options = options.parse_args()
    receiver = ThreadingHTTPServer(("127.0.0.1", 0), Receiver)
    receiver.daemon_threads = True
    threading.Thread(target=receiver.serve_forever, daemon=True).start()
    folder = Path(options.folder or tempfile.mkdtemp(prefix="quackapi-soak-"))
    folder.mkdir(parents=True, exist_ok=True)
    server = Server(options.binary, Path(options.extension).resolve(), folder, receiver.server_port)
    load = Load(server, options.clients)
    out = open(options.out, "w") if options.out else None
    end = time.monotonic() + options.seconds
    number = 0
    try:
        while time.monotonic() < end:
            number += 1
            load.run_round(options.round, options.kill)
            busy = (0, 0, 0) if options.kill else server.size()
            if options.kill:
                server.start()
                load.killing = False
            verify(load, options.kill)
            time.sleep(12)  # Idle workers and connections leave after 10 seconds.
            memory, files, threads = server.size()
            held = server.rows("SELECT sum(memory_usage_bytes) // 1048576 AS mib FROM duckdb_memory();")[0]["mib"]
            requests = sum(load.statuses.values())
            times = sorted(t for name, all in load.times.items() if name in ("read_item", "order") for t in all)
            p50, p99 = (times[int(len(times) * q)] * 1000 if times else 0 for q in (0.5, 0.99))
            line = (
                f"{number},{time.strftime('%H:%M:%S')},{requests},{p50:.1f},{p99:.1f},{memory},{busy[0]},{held},"
                f"{files},{threads},{len(load.problems)}"
            )
            head = "round,time,requests,p50_ms,p99_ms,idle_mib,busy_mib,duckdb_mib,files,threads,problems"
            for target in filter(None, (sys.stdout, out)):
                print(head + "\n" + line if number == 1 else line, file=target, flush=True)
            if number == 1:
                print(dict(load.statuses), flush=True)
        server.sql("FROM quackapi_stop(wait := true);")
        server.process.stdin.close()
        # 1: a statement failed on the way. A crash is negative.
        if (code := server.process.wait(60)) not in (0, 1):
            load.problem(f"the process ended with {code}")
    finally:
        if server.process.poll() is None:
            server.process.kill()
    print(f"{number} rounds, {len(load.problems)} problems, files in {folder}")
    sys.exit(bool(load.problems))


if __name__ == "__main__":
    main()
