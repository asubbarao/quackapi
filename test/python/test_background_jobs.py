"""ASYNC and IDEMPOTENT routes: answers, retries, who may read a result, and what a crash or a restart leaves.

Usage: python test/python/test_background_jobs.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path

MARK = "--- end of answer ---"


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Answer:
    def __init__(self, response):
        self.status = response.status
        self.headers = response.headers
        self.body = response.read()

    def json(self):
        return json.loads(self.body)

    def __repr__(self):
        return f"{self.status} {self.body!r} {dict(self.headers)}"


class App:
    """A duckdb process with quackapi loaded that serves while taking SQL from this test."""

    def __init__(self, binary, extension, database, setup, options=""):
        self.port = free_port()
        self.errors = tempfile.TemporaryFile("w+")
        self.process = subprocess.Popen(
            [binary, "-unsigned", "-no-agent", str(database)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=self.errors,
            text=True,
        )
        self.sql(".mode json")
        self.sql(f"LOAD '{extension}';")
        self.sql(setup)
        self.serve(self.port, options)
        problems = self.stderr()
        assert "Error" not in problems, problems

    def stderr(self):
        self.errors.seek(0)
        return self.errors.read()

    def serve(self, port, options=""):
        # Not through sql(): httpfs, where it can be loaded, warns about httplib in the middle of the rows.
        self.run(f"FROM quackapi_serve({port}, access_log := false, http_client := 'httplib' {options});")

    def run(self, text):
        """What the statements print."""
        self.process.stdin.write(f"{text}\n.print '{MARK}'\n")
        self.process.stdin.flush()
        lines = []
        while True:
            line = self.process.stdout.readline()
            assert line, "duckdb ended: " + self.stderr()
            if line.rstrip().endswith(MARK):
                # After a failed statement, the opening bracket of its rows comes first.
                break
            lines.append(line)
        return "".join(lines)

    def sql(self, text):
        """The rows of the last statement that returned any."""
        answer = self.run(text).strip()
        rows = []
        while answer:
            rows, end = json.JSONDecoder().raw_decode(answer)
            answer = answer[end:].strip()
        return rows

    def request(self, method, path, body=None, headers=None):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=60)
        headers = dict(headers or {})
        if isinstance(body, (dict, list)):
            body = json.dumps(body)
            headers.setdefault("Content-Type", "application/json")
        connection.request(method, path, body, headers)
        try:
            return Answer(connection.getresponse())
        finally:
            connection.close()

    def job(self, path, headers=None, until=("done", "failed"), seconds=30):
        deadline = time.monotonic() + seconds
        while True:
            answer = self.request("GET", path, headers=headers)
            assert answer.status == 200, answer
            if answer.json()["status"] in until:
                return answer.json()
            assert time.monotonic() < deadline, answer
            time.sleep(0.02)

    def kill(self):
        self.process.kill()
        self.process.wait()

    def close(self):
        self.sql("FROM quackapi_stop(wait := true);")
        self.process.stdin.close()
        # 1: a statement failed on the way, which some tests want. A crash is negative.
        assert self.process.wait(timeout=60) in (0, 1), self.stderr()


ANN, BOB = {"X-API-Key": "ann-key"}, {"X-API-Key": "bob-key"}
ANN_AGAIN = {"X-API-Key": "ann-second-key"}
AUTH = """
CREATE AUTH api AS API_KEY;
FROM quackapi_add_api_key('api', 'ann-key', 'ann');
FROM quackapi_add_api_key('api', 'ann-second-key', 'ann');
FROM quackapi_add_api_key('api', 'bob-key', 'bob');
CREATE AUTH other AS API_KEY;
FROM quackapi_add_api_key('other', 'ann-key', 'ann');
"""
# About a second per 10 million rows; the sum cannot be answered from statistics.
SLOW = "(SELECT sum(sin(a.range * b.range)) FROM range(100000) a, range({n}) b)"


def test_async(app):
    accepted = app.request("POST", "/reports", {"n": 3}, ANN)
    assert accepted.status == 202, accepted
    path = accepted.headers["Location"]
    assert re.fullmatch(r"/jobs/job_[0-9a-f]{32}", path)
    assert accepted.json() == {"job_id": path[6:], "status": "queued", "status_url": path}
    job = app.job(path, ANN)
    assert job["status"] == "done" and job["response_status"] == 201 and job["attempts"] == 1, job
    assert job["result"] == [{"n": 3, "who": "ann"}] and job["result_url"] == path + "/result", job
    finished = datetime.fromisoformat(job["finished_at"].replace("Z", "+00:00"))
    assert abs((datetime.now(timezone.utc) - finished).total_seconds()) < 60, job
    result = app.request("GET", path + "/result", headers=ANN)
    assert (result.status, result.json()) == (201, [{"n": 3, "who": "ann"}]), result
    assert result.headers["Content-Type"] == "application/json" and result.headers["Cache-Control"] == "no-store"
    assert app.request("HEAD", path, headers=ANN).status == 200

    # Wrong input is answered at once, and nothing is queued for it.
    before = app.sql("SELECT count(*) AS n FROM quackapi_jobs;")
    assert app.request("POST", "/reports", {"n": 0}, ANN).status == 422
    assert app.request("POST", "/reports", {"n": "x"}, ANN).status == 422
    assert app.request("POST", "/reports", {"n": 1}).status == 401
    assert app.sql("SELECT count(*) AS n FROM quackapi_jobs;") == before

    # Only the caller who made the job reads it. Another key of the same person is the same caller.
    assert app.request("GET", path, headers=ANN_AGAIN).status == 200
    for address in (path, path + "/result"):
        assert app.request("GET", address).status == 401
        assert app.request("GET", address, headers={"X-API-Key": "wrong"}).status == 401
        refused = app.request("GET", address, headers=BOB)
        missing = app.request("GET", "/jobs/job_" + "0" * 32, headers=BOB)
        assert (refused.status, refused.body) == (missing.status, missing.body) == (404, b'{"detail":"Not Found"}')
    # Nobody else cancels it either, and what has ended cannot be cancelled.
    assert app.request("DELETE", path).status == 401
    assert app.request("DELETE", path, headers=BOB).status == 404
    assert app.request("DELETE", path, headers=ANN).status == 409
    assert app.request("DELETE", path + "/result", headers=ANN).status == 404
    assert app.request("GET", path + "/other", headers=ANN).status == 404

    # The handler's own status, headers and body, in the format that the client asked for.
    path = app.request("POST", "/custom").headers["Location"]
    app.job(path)
    result = app.request("GET", path + "/result")
    assert (result.status, result.body, result.headers["X-Rows"]) == (418, b"<b>tea</b>", "1"), result
    path = app.request("POST", "/reports", {"n": 4}, {**ANN, "Accept": "text/csv"}).headers["Location"]
    app.job(path, ANN)
    assert app.request("GET", path + "/result", headers=ANN).body == b"n,who\n4,ann\n"

    # Every type of argument survives storage.
    body = {"items": [{"id": 1, "due": "2026-01-02 03:04:05"}], "price": "12345678901234567.89", "blank": None}
    path = app.request("POST", "/typed", body).headers["Location"]
    job = app.job(path)
    assert job["result"] == [
        {
            "t": "STRUCT(items STRUCT(id INTEGER, due TIMESTAMP)[], price DECIMAL(20,2), blank VARCHAR)",
            "id": 1,
            "due": "2026-01-02 03:04:05",
            "price": "12345678901234567.89",
            "blank": None,
        }
    ], job
    raw = bytes(range(256))
    path = app.request("POST", "/raw", raw, {"Content-Type": "application/octet-stream"}).headers["Location"]
    assert app.job(path)["result"] == [{"h": raw.hex().upper()}]
    form = b'--x\r\nContent-Disposition: form-data; name="file"; filename="a.bin"\r\n\r\n' + raw + b"\r\n--x--\r\n"
    path = app.request("POST", "/measure", form, {"Content-Type": "multipart/form-data; boundary=x"}).headers[
        "Location"
    ]
    assert app.job(path)["result"] == [{"bytes": 256, "name": "a.bin"}]

    # A handler of several statements is one job.
    path = app.request("POST", "/batch", {"id": 1, "rows": 5}).headers["Location"]
    assert app.job(path)["result"] == [{"before": 5, "after": 6}]


def test_async_failures(app):
    # A server error is tried again; the last answer is kept.
    path = app.request("POST", "/fails/503").headers["Location"]
    job = app.job(path)
    assert job["status"] == "failed" and job["attempts"] == 3 and job["response_status"] == 503, job
    assert job["error"] == {"detail": "try later"}, job
    listed = app.sql(f"SELECT route, status, attempts, error FROM quackapi_async_jobs() WHERE job_id = '{path[6:]}';")
    assert listed == [{"route": "fails", "status": "failed", "attempts": 3, "error": "try later"}], listed
    assert app.request("GET", path + "/result").status == 503
    # A refusal is not.
    job = app.job(app.request("POST", "/fails/404").headers["Location"])
    assert job["status"] == "failed" and job["attempts"] == 1 and job["response_status"] == 404, job
    # The time limit.
    path = app.request("POST", "/slow/limited").headers["Location"]
    job = app.job(path)
    assert job["status"] == "failed" and job["attempts"] == 1 and job["response_status"] == 504, job
    # A client that asks for the result too early hears when to come back.
    path = app.request("POST", "/slow/unlimited").headers["Location"]
    job = app.job(path, until=("running",))
    early = app.request("GET", path + "/result")
    assert early.status == 202 and early.headers["Retry-After"] == "1" and early.json()["status"] == "running", early
    # An operator cancels it by its id.
    assert app.sql(f"SELECT quackapi_cancel_request('{path[6:]}') AS ok;") == [{"ok": True}]
    job = app.job(path)
    assert job["status"] == "failed" and job["attempts"] == 1 and job["response_status"] == 503, job
    assert job["error"] == {"detail": "Job cancelled"}, job


def test_cancel_and_progress(app):
    """A job is cancelled in every state, tells how far it is, and knows its own id."""
    # Running, by its caller.
    path = app.request("POST", "/slow/unlimited").headers["Location"]
    app.job(path, until=("running",))
    cancelled = app.request("DELETE", path)
    assert cancelled.status == 200 and cancelled.json()["status"] == "failed", cancelled
    deadline = time.monotonic() + 5
    while app.sql("SELECT count(*) AS n FROM quackapi_active_requests() WHERE route_name = 'slow_unlimited';")[0]["n"]:
        assert time.monotonic() < deadline, "the handler still runs"
        time.sleep(0.05)
    # Waiting for its next try.
    path = app.request("POST", "/fails-slowly").headers["Location"]
    deadline = time.monotonic() + 10
    while (job := app.request("GET", path).json())["status"] != "queued" or job["attempts"] != 1:
        assert time.monotonic() < deadline, job
        time.sleep(0.02)
    assert app.sql(f"SELECT quackapi_cancel_request('{path[6:]}') AS ok;") == [{"ok": True}]
    job = app.job(path)
    assert job["attempts"] == 1 and job["error"] == {"detail": "Job cancelled"}, job
    assert app.request("GET", path + "/result").status == 503

    # A client cannot say which job this is.
    path = app.request("POST", "/progress", {"job_id": "job_" + "0" * 32}).headers["Location"]
    deadline = time.monotonic() + 10
    while "progress" not in (job := app.request("GET", path).json()):
        assert time.monotonic() < deadline and job["status"] in ("queued", "running"), job
        time.sleep(0.02)
    assert job["status"] == "running" and job["progress"] == 50.0 and job["message"] == "half", job
    assert app.job(path)["result"] == [{"id": path[6:], "attempt": 1}]


def test_policy(app):
    path = app.request("POST", "/mine", headers=ANN).headers["Location"]
    assert app.job(path, ANN)["result"] == [{"owner": "ann", "secret": 1}]


def test_idempotency(app):
    key = {"Idempotency-Key": "order-1"}
    first = app.request("POST", "/orders", {"item": "tea"}, {**ANN, **key})
    assert first.status == 201 and "Idempotent-Replayed" not in first.headers, first
    again = app.request("POST", "/orders", {"item": "tea"}, {**ANN, **key})
    assert (again.status, again.body, again.headers["Idempotent-Replayed"]) == (201, first.body, "true"), again
    assert again.headers["X-Item"] == first.headers["X-Item"] == "tea"
    assert app.request("POST", "/orders", {"item": "tea"}, {**ANN_AGAIN, **key}).body == first.body
    # The key belongs to one caller, one route and one request.
    other = app.request("POST", "/orders", {"item": "tea"}, {**BOB, **key})
    assert other.status == 201 and other.body != first.body, other
    assert app.request("POST", "/orders", {"item": "cake"}, {**ANN, **key}).status == 422
    assert app.request("POST", "/orders?x=1", {"item": "tea"}, {**ANN, **key}).status == 422
    assert app.request("POST", "/orders", {"item": "tea"}, key).status == 401
    # Without a key the handler runs every time.
    assert (
        app.request("POST", "/orders", {"item": "a"}, ANN).body
        != app.request("POST", "/orders", {"item": "a"}, ANN).body
    )
    for bad in ("", "x" * 256):
        assert app.request("POST", "/orders", {"item": "tea"}, {**ANN, "Idempotency-Key": bad}).status == 400
    assert app.request("POST", "/strict", {"item": "tea"}, ANN).status == 400

    # A request that failed changed nothing, so its key is free again.
    fail = {**ANN, "Idempotency-Key": "will-fail"}
    count = app.sql("SELECT count(*) AS n FROM orders;")
    assert app.request("POST", "/half", {"item": "bad"}, fail).status == 500
    assert app.sql("SELECT count(*) AS n FROM orders;") == count
    assert app.request("POST", "/half", {"item": "good"}, fail).status == 200

    # Many copies at once: one runs, the others are told to wait or get its answer.
    with ThreadPoolExecutor(16) as pool:
        burst = {**ANN, "Idempotency-Key": "burst"}
        answers = list(pool.map(lambda _: app.request("POST", "/slow-orders", {"item": "burst"}, burst), range(16)))
    assert {answer.status for answer in answers} <= {200, 409}, answers
    assert app.sql("SELECT count(*) AS n FROM orders WHERE item = 'burst';") == [{"n": 1}]
    assert len({answer.body for answer in answers if answer.status == 200}) == 1

    # ASYNC and IDEMPOTENT: the same job.
    both = {**ANN, "Idempotency-Key": "job"}
    paths = {app.request("POST", "/reports-once", {"n": 1}, both).headers["Location"] for _ in range(3)}
    assert len(paths) == 1
    app.job(paths.pop(), ANN)
    assert app.sql("SELECT count(*) AS n FROM orders WHERE item = 'once';") == [{"n": 1}]


def test_other_database(app):
    key = {"Idempotency-Key": "elsewhere"}
    first = app.request("POST", "/elsewhere", headers=key)
    assert first.status == 200, first
    assert app.request("POST", "/elsewhere", headers=key).body == first.body
    assert app.sql("SELECT count(*) AS n FROM elsewhere.log;") == [{"n": 1}]
    # What a crash between the two commits leaves.
    app.sql(
        "UPDATE quackapi_idempotency_keys SET status = NULL WHERE key_hash IN "
        "(SELECT key_hash FROM quackapi_idempotency_keys ORDER BY created_at DESC LIMIT 1);"
    )
    unknown = app.request("POST", "/elsewhere", headers=key)
    assert unknown.status == 409 and b"Check whether" in unknown.body, unknown
    assert app.sql("SELECT count(*) AS n FROM elsewhere.log;") == [{"n": 1}]

    # A commit that did nothing in the other database, and says so, leaves no such doubt.
    key = {"Idempotency-Key": "refused"}
    with ThreadPoolExecutor(1) as pool:
        refused = pool.submit(app.request, "POST", "/elsewhere-once", headers=key)
        time.sleep(0.7)
        app.sql("INSERT INTO elsewhere.once VALUES (1);")
        assert refused.result().status in (409, 500), refused.result()
    app.sql("DELETE FROM elsewhere.once;")
    assert app.request("POST", "/elsewhere-once", headers=key).status == 200


SETUP = (
    AUTH
    + f"""
SET threads = 2;
CREATE QUEUE async WITH (max_attempts = 3, visibility_timeout = '2s', backoff_base_seconds = 0);
CREATE ROUTE reports POST '/reports' STATUS 201 REQUIRE api ASYNC PARAM n INTEGER GE 1
  AS SELECT $n AS n, $claims_sub AS who;
CREATE ROUTE custom POST '/custom' ASYNC
  AS SELECT '<b>tea</b>' AS html, 418 AS response_status, MAP {{'X-Rows': '1'}} AS response_headers;
CREATE ROUTE typed POST '/typed' ASYNC
  BODY TYPE '{{"items":[{{"id":"INTEGER","due":"TIMESTAMP"}}],"price":"DECIMAL(20,2)","blank":"VARCHAR"}}'
  AS SELECT typeof($body) AS t, $body.items[1].id AS id, $body.items[1].due::VARCHAR AS due, $body.price::VARCHAR AS price,
            $body.blank AS blank;
CREATE ROUTE raw POST '/raw' ASYNC BODY BLOB AS SELECT hex($body) AS h;
CREATE TABLE batches (id INTEGER, rows BIGINT);
CREATE ROUTE batch POST '/batch' ASYNC PARAM id INTEGER AS $$
  LET made AS INSERT INTO batches SELECT $id, count(*) FROM range($rows::BIGINT) RETURNING *;
  UPDATE batches SET rows = rows + 1 WHERE id = $id;
  SELECT made.rows AS before, batches.rows AS after FROM made JOIN batches USING (id);
$$;
CREATE ROUTE measure POST '/measure' ASYNC PARAM file UPLOAD AS SELECT octet_length($file.content) AS bytes, $file.filename AS name;
CREATE ROUTE fails POST '/fails/:code' ASYNC AS SELECT quackapi_error($code::INTEGER, 'try later') AS e;
CREATE QUEUE patient WITH (max_attempts = 5, backoff_base_seconds = 60);
CREATE ROUTE fails_slowly POST '/fails-slowly' ASYNC (queue = patient) AS SELECT quackapi_error(503, 'try later') AS e;
CREATE ROUTE progress POST '/progress' ASYNC AS $$
  SELECT quackapi_job_progress($job_id, 50, 'half');
  SELECT sleep_ms(1500);
  SELECT $job_id AS id, $job_attempt AS attempt;
$$;
CREATE ROUTE slow_limited POST '/slow/limited' ASYNC (timeout = '1s') AS SELECT {SLOW.format(n=1000000)} AS n;
CREATE ROUTE slow_unlimited POST '/slow/unlimited' ASYNC (timeout = '1h') AS SELECT {SLOW.format(n=1000000)} AS n;

CREATE SEQUENCE order_id;
CREATE TABLE orders (id BIGINT DEFAULT nextval('order_id'), item VARCHAR, who VARCHAR);
CREATE ROUTE orders POST '/orders' STATUS 201 REQUIRE api IDEMPOTENT
  AS INSERT INTO orders (item, who) VALUES ($item, $claims_sub)
     RETURNING id, MAP {{'X-Item': item}} AS response_headers;
CREATE ROUTE strict POST '/strict' REQUIRE api IDEMPOTENT (required = true)
  AS INSERT INTO orders (item) VALUES ($item) RETURNING id;
CREATE ROUTE half POST '/half' REQUIRE api IDEMPOTENT
  AS INSERT INTO orders (item) VALUES ($item) RETURNING CASE WHEN item = 'bad' THEN error('no') ELSE id END AS id;
CREATE ROUTE slow_orders POST '/slow-orders' REQUIRE api IDEMPOTENT
  AS INSERT INTO orders (item, who) SELECT $item, {SLOW.format(n=100)}::VARCHAR RETURNING id;
CREATE ROUTE reports_once POST '/reports-once' REQUIRE api ASYNC IDEMPOTENT PARAM n INTEGER
  AS INSERT INTO orders (item) VALUES ('once') RETURNING id;
ATTACH ':memory:' AS elsewhere;
CREATE TABLE elsewhere.log (seen TIMESTAMP);
CREATE ROUTE elsewhere POST '/elsewhere' IDEMPOTENT (shared_keys = true)
  AS INSERT INTO elsewhere.log VALUES (now()::TIMESTAMP) RETURNING seen;
CREATE TABLE elsewhere.once (id INTEGER PRIMARY KEY);
CREATE ROUTE elsewhere_once POST '/elsewhere-once' IDEMPOTENT (shared_keys = true)
  AS INSERT INTO elsewhere.once VALUES (1) RETURNING id, sleep_ms(1500) IS NULL AS slept;
"""
)

POLICY = """
CREATE TABLE notes AS SELECT * FROM (VALUES ('ann', 1), ('bob', 2)) t(owner, secret);
CREATE ROW ACCESS POLICY own AS (owner VARCHAR) RETURNS BOOLEAN USING (owner = $claims_sub);
CREATE ROUTE mine POST '/mine' REQUIRE api ASYNC AS SELECT owner, secret FROM notes;
ALTER TABLE notes ADD ROW ACCESS POLICY own ON (owner);
"""

CRASH = (
    AUTH
    + f"""
CREATE TABLE IF NOT EXISTS runs (n INTEGER);
CREATE QUEUE async WITH (max_attempts = 5, visibility_timeout = '2s', backoff_base_seconds = 0);
CREATE QUEUE once WITH (max_attempts = 1, visibility_timeout = '2s', backoff_base_seconds = 0);
CREATE ROUTE work POST '/work' REQUIRE api ASYNC AS SELECT $n::INTEGER AS n, SLOW AS s;
CREATE ROUTE once POST '/once' REQUIRE api ASYNC (queue = once) AS SELECT SLOW AS s;
CREATE ROUTE quick POST '/quick' REQUIRE api ASYNC AS INSERT INTO runs VALUES ($n::INTEGER) RETURNING n;
CREATE ROUTE pay POST '/pay' REQUIRE api IDEMPOTENT AS INSERT INTO runs VALUES ($n::INTEGER) RETURNING n, uuid() AS id;
"""
)


def test_crash_and_restart(start, directory):
    """Kills the process with work in progress, and serves the same file again."""
    database = Path(directory) / "crash.db"
    slow, quick = CRASH.replace("SLOW", SLOW.format(n=1000000)), CRASH.replace("SLOW", "1")
    app = start(database, slow)
    work = app.request("POST", "/work", {"n": 7}, ANN).headers["Location"]
    once = app.request("POST", "/once", {}, ANN).headers["Location"]
    app.job(work, ANN, until=("running",))
    app.job(once, ANN, until=("running",))
    # Both workers are busy, so this one stays queued.
    queued = app.request("POST", "/quick", {"n": 1}, ANN).headers["Location"]
    key = {**ANN, "Idempotency-Key": "pay-1"}
    paid = app.request("POST", "/pay", {"n": 2}, key)
    assert paid.status == 200, paid
    # The lease is 2 seconds; the worker keeps renewing it.
    time.sleep(3)
    assert app.request("GET", work, headers=ANN).json()["attempts"] == 1
    app.kill()

    app = start(database, quick)
    job = app.job(work, ANN)
    assert job["status"] == "done" and job["attempts"] == 2 and job["result"] == [{"n": 7, "s": 1}], job
    assert app.job(queued, ANN)["result"] == [{"n": 1}]
    # At most once: the only attempt was lost.
    job = app.job(once, ANN)
    assert job["status"] == "failed" and job["attempts"] == 1, job
    assert app.request("GET", once + "/result", headers=ANN).status == 500
    # The key still gives the first answer.
    again = app.request("POST", "/pay", {"n": 2}, key)
    assert (again.status, again.body) == (200, paid.body), again
    assert app.sql("SELECT count(*) AS n FROM runs WHERE n = 2;") == [{"n": 1}]
    app.close()

    # A server that is stopped gives its work back at once, which does not use up an attempt, and a job waits for its route.
    app = start(database, slow)
    work = app.request("POST", "/work", {"n": 8}, ANN).headers["Location"]
    app.job(work, ANN, until=("running",))
    app.sql(f"FROM quackapi_stop({app.port});")
    deadline = time.monotonic() + 10
    while app.sql("SELECT status FROM quackapi_jobs ORDER BY id DESC LIMIT 1;") != [{"status": "pending"}]:
        assert time.monotonic() < deadline
    app.process.stdin.close()
    app.process.wait(timeout=30)
    app = start(database, AUTH)
    time.sleep(1.5)
    waiting = app.request("GET", work, headers=ANN)
    assert waiting.json()["status"] == "queued", waiting
    app.sql("CREATE ROUTE work POST '/work' REQUIRE api ASYNC AS SELECT $n::INTEGER AS n;")
    job = app.job(work, ANN)
    assert job["attempts"] == 1 and job["result"] == [{"n": 8}], job
    app.close()


ZONES = "CREATE ROUTE zoned POST '/zoned' ASYNC AS SELECT 1 AS n;"


def test_time_zones(start, directory):
    """A job is due when it is made, also when the process that finds it was started in another time zone."""
    database = Path(directory) / "zones.db"
    app = start(database, "SET GLOBAL TimeZone = 'Asia/Tokyo'; " + ZONES, ", job_workers := 0")
    path = app.request("POST", "/zoned").headers["Location"]
    app.close()
    app = start(database, "SET GLOBAL TimeZone = 'America/Los_Angeles'; " + ZONES)
    assert app.job(path, seconds=10)["status"] == "done"
    app.close()


OLD_ROWS = """
CREATE QUEUE short WITH (keep = '1h');
CREATE QUEUE forever;
CREATE ROUTE job POST '/job' ASYNC AS SELECT 1 AS n;
CREATE ROUTE pay POST '/pay' IDEMPOTENT (shared_keys = true) AS SELECT 1 AS n;
"""


def test_old_rows_are_deleted(start, directory):
    """Also by a server without workers, also many, and also when the route that made them is gone."""
    database = Path(directory) / "old.db"
    app = start(database, OLD_ROWS)
    app.job(app.request("POST", "/job").headers["Location"])
    app.job(app.request("POST", "/job").headers["Location"])
    app.request("POST", "/pay", headers={"Idempotency-Key": "k"})
    app.sql("UPDATE quackapi_jobs SET updated_at = updated_at - INTERVAL 2 DAY WHERE id = 2;")
    app.sql("UPDATE quackapi_idempotency_keys SET expires_at = expires_at - INTERVAL 30 DAY;")
    app.sql(
        """INSERT INTO quackapi_jobs (id, queue, payload, status, max_attempts, visible_at, created_at, updated_at)
           SELECT 100 + i, if(i < 20000, 'short', 'forever'), '{}', if(i = 0, 'pending', 'done'), 3, t, t, t
           FROM (SELECT make_timestamp(epoch_us(now())) - INTERVAL 2 HOUR AS t), range(20001) r(i);"""
    )
    app.close()
    app = start(database, OLD_ROWS.split("CREATE ROUTE")[0], ", job_workers := 0")
    query = "SELECT " + ", ".join(
        f"(SELECT count(*) FROM {table}) AS {table}"
        for table in ("quackapi_jobs", "quackapi_async_jobs", "quackapi_idempotency_keys")
    )
    # Left: the job that is not old, the one that never ran, and the one whose queue keeps everything.
    wanted = [{"quackapi_jobs": 3, "quackapi_async_jobs": 1, "quackapi_idempotency_keys": 0}]
    deadline = time.monotonic() + 20
    while (left := app.sql(query + ";")) != wanted:
        assert time.monotonic() < deadline, left
        time.sleep(0.1)
    app.close()


def test_lost_lease(start, directory):
    """A worker that lost its job must not store an answer over the new owner's."""
    app = start(Path(directory) / "lease.db", CRASH.replace("SLOW", SLOW.format(n=1000000)))
    path = app.request("POST", "/work", {"n": 1}, ANN).headers["Location"]
    app.job(path, ANN, until=("running",))
    # As if its lease had run out and SQL elsewhere had claimed the job and finished it.
    app.sql(
        "UPDATE quackapi_jobs SET delivery_generation = delivery_generation + 1, visible_at = now() + INTERVAL 1 DAY;"
    )
    time.sleep(2)
    assert app.sql("SELECT count(*) AS n FROM quackapi_active_requests() WHERE route_name = 'work';") == [{"n": 0}]
    assert app.request("GET", path, headers=ANN).json()["status"] == "running"
    app.close()


def test_clock_is_set(start, directory):
    """The machine's clock jumps while jobs run and wait: each still runs once, and none waits for the old time."""
    setup = CRASH.replace("SLOW", SLOW.format(n=3000)).replace("'2s'", "'600s'")
    app = start(Path(directory) / "clock.db", setup, ", job_workers := 2")
    # Ahead by an hour: to the database, the leases of running jobs have run out.
    paths = [app.request("POST", route, {"n": 1}, ANN).headers["Location"] for route in ("/work", "/once")]
    for path in paths:
        app.job(path, ANN, until=("running",))
    app.sql("UPDATE quackapi_jobs SET visible_at = visible_at - INTERVAL 1 HOUR WHERE status = 'running';")
    for path in paths:
        job = app.job(path, ANN, seconds=120)
        assert job["status"] == "done" and job["attempts"] == 1, job
    app.close()

    # Back by an hour: a job that waits was due an hour from now, and written then.
    database = Path(directory) / "back.db"
    app = start(database, CRASH.replace("SLOW", "1"), ", job_workers := 0")
    path = app.request("POST", "/quick", {"n": 1}, ANN).headers["Location"]
    app.sql(
        "UPDATE quackapi_jobs SET visible_at = visible_at + INTERVAL 1 HOUR, updated_at = updated_at + INTERVAL 1 HOUR;"
    )
    second = free_port()
    app.serve(second)
    assert app.job(path, ANN, seconds=10)["status"] == "done"
    app.close()


def test_two_servers(start, directory):
    """More workers, on two servers of one process: every job runs once."""
    # A long lease: on a slow machine, a job whose lease runs out would run twice.
    setup = CRASH.replace("SLOW", "1").replace("'2s'", "'60s'")
    app = start(Path(directory) / "two.db", setup, ", job_workers := 8")
    second = free_port()
    app.serve(second, ", job_workers := 8")
    with ThreadPoolExecutor(8) as pool:
        paths = list(pool.map(lambda n: app.request("POST", "/quick", {"n": n}, ANN).headers["Location"], range(200)))
        jobs = list(pool.map(lambda path: app.job(path, ANN, seconds=60), paths))
    assert all(job["status"] == "done" and job["attempts"] == 1 for job in jobs), [
        job for job in jobs if job["status"] != "done" or job["attempts"] != 1
    ][:3]
    assert app.sql("SELECT count(*) AS n, count(DISTINCT n) AS d FROM runs;") == [{"n": 200, "d": 200}]
    app.sql(f"FROM quackapi_stop({second});")
    app.close()

    # A server without workers leaves the job alone.
    app = start(Path(directory) / "none.db", CRASH.replace("SLOW", "1"), ", job_workers := 0")
    path = app.request("POST", "/quick", {"n": 1}, ANN).headers["Location"]
    time.sleep(1.5)
    assert app.request("GET", path, headers=ANN).json()["status"] == "queued"
    # A job that anyone could make does not run the SQL of a route that needs sign-in by now.
    app.sql("CREATE ROUTE private POST '/private' ASYNC AS SELECT 'hello' AS answer;")
    path = app.request("POST", "/private", {}).headers["Location"]
    app.sql("CREATE OR REPLACE ROUTE private POST '/private' REQUIRE api ASYNC AS SELECT 'secret' AS answer;")
    app.serve(free_port())
    job = app.job(path)
    assert job["status"] == "failed" and "secret" not in str(job), job
    assert b"secret" not in app.request("GET", path + "/result").body
    app.close()


# Handlers that keep planning statements of their own, or that spend long on one batch of rows.
BUSY = {
    "script": "$$ SELECT count(quackapi_run_route('one')) AS n FROM range(100000000); $$",
    "dispatch": "SELECT count(quackapi_selfdispatch('SELECT ' || i)) AS n FROM range(100000000) t(i)",
    "progress": "SELECT count(quackapi_job_progress($job_id, i % 100)) AS n FROM range(100000000) t(i)",
    "password": "SELECT count(quackapi_hash_password('secret' || i)) AS n FROM range(100000000) t(i)",
}
ENDINGS = {
    "end of input": ("", 0),
    ".exit": (".exit\n", 0),
    ".open": (".open :memory:\nSELECT 1;\n", 0),
    ".exit 1": (".exit 1\n", 1),
    "error with .bail on": (".bail on\nSELECT error('stop here');\n", 1),
}


def test_leaving_the_shell(start, directory):
    """The shell ends while jobs and a request are running. Nobody calls quackapi_stop()."""

    def leave(arguments):
        number, ((kind, handler), (ending, (text, status))) = arguments
        database = Path(directory) / f"leave{number}.db"
        app = start(
            database,
            f"""
CREATE QUEUE async WITH (max_attempts = 2);
CREATE ROUTE one GET '/one' AS SELECT 1 AS one;
CREATE ROUTE slow GET '/slow' AS SELECT {SLOW.format(n=100000000)} AS s;
CREATE ROUTE busy POST '/busy' ASYNC AS {handler};
""",
        )
        what = f"{kind}, {ending}"
        paths = [app.request("POST", "/busy", {}).headers["Location"] for _ in range(2)]
        for path in paths:
            app.job(path, until=("running",))
        waiting = socket.create_connection(("127.0.0.1", app.port))
        waiting.sendall(b"GET /slow HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
        time.sleep(0.3 + number % 4 * 0.05)
        started = time.monotonic()
        app.process.communicate(text, timeout=60)
        took = time.monotonic() - started
        waiting.close()
        assert app.process.returncode == status, (what, app.process.returncode, app.stderr())
        assert took < 5, (what, took)
        # The jobs went back to the queue, which does not use up an attempt.
        left = json.loads(
            subprocess.run(
                [
                    app.process.args[0],
                    "-no-agent",
                    "-json",
                    str(database),
                    "-c",
                    "SELECT status, attempts FROM quackapi_jobs",
                ],
                capture_output=True,
                text=True,
                check=True,
            ).stdout
        )
        assert left == [{"status": "pending", "attempts": 0}] * 2, (what, left)

    cases = enumerate((busy, ending) for busy in BUSY.items() for ending in ENDINGS.items())
    with ThreadPoolExecutor(4) as several:
        list(several.map(leave, cases))


def test_done_means_written(start, directory):
    """A job may take longer than a request may. It is done only when what it wrote is kept."""
    slow = SLOW.format(n=1000)
    big = "INSERT INTO written SELECT '{0}' FROM range(5000) RETURNING who, repeat('x', 500) AS padding"
    app = start(
        Path(directory) / "long.db",
        f"""
CREATE TABLE written (who VARCHAR);
CREATE ROUTE script POST '/script' ASYNC AS $$
  LET slow AS SELECT {slow} AS n;
  INSERT INTO written SELECT 'script' FROM slow RETURNING who;
$$;
CREATE ROUTE single POST '/single' ASYNC AS INSERT INTO written SELECT 'single' WHERE {slow} IS NOT NULL RETURNING who;
CREATE ROUTE big POST '/big' ASYNC AS {big.format('big')};
CREATE ROUTE big_script POST '/big_script' ASYNC AS $$ LET one AS SELECT 1 AS n; {big.format('big_script')}; $$;
CREATE ROUTE limited POST '/limited' ASYNC (timeout = '1s') AS
  INSERT INTO written SELECT 'limited' WHERE {SLOW.format(n=10000000)} IS NOT NULL RETURNING who;
""",
        ", query_timeout_ms := 100, max_response_bytes := 1000000",
    )
    for name, status, rows in (
        ("script", "done", 1),
        ("single", "done", 1),
        ("big", "failed", 0),
        ("big_script", "failed", 0),
        ("limited", "failed", 0),
    ):
        job = app.job(app.request("POST", f"/{name}", {}).headers["Location"])
        kept = app.sql(f"SELECT count(*) AS n FROM written WHERE who = '{name}';")[0]["n"]
        assert (job["status"], kept) == (status, rows), (name, job, kept)
    app.close()


def test_server_from_a_dispatch(start, directory):
    """Leaving the shell when a self-dispatch, whose connection is long gone, has started the server."""
    app = start(Path(directory) / "dispatch.db", "CREATE ROUTE one GET '/one' AS SELECT 1 AS one;")
    app.sql(f"FROM quackapi_stop({app.port});")
    app.port = free_port()
    app.run(
        f"SELECT quackapi_selfdispatch('FROM quackapi_serve({app.port}, http_client := ''httplib'', "
        "access_log := false)').status;"
    )
    app.sql(f"CREATE ROUTE busy POST '/busy' ASYNC AS {BUSY['script']};")
    app.job(app.request("POST", "/busy", {}).headers["Location"], until=("running",))
    app.process.communicate("", timeout=30)
    assert app.process.returncode == 0, (app.process.returncode, app.stderr())


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])

    def start(database, setup, options=""):
        return App(binary, extension, database, setup, options)

    with tempfile.TemporaryDirectory() as directory:
        app = start(Path(directory) / "app.db", SETUP)
        for test in (test_async, test_async_failures, test_cancel_and_progress, test_idempotency, test_other_database):
            test(app)
            print("ok", test.__name__)
        app.sql(POLICY)
        test_policy(app)
        print("ok test_policy")
        app.close()
        for test in (
            test_crash_and_restart,
            test_time_zones,
            test_old_rows_are_deleted,
            test_lost_lease,
            test_done_means_written,
            test_clock_is_set,
            test_two_servers,
            test_leaving_the_shell,
            test_server_from_a_dispatch,
        ):
            test(start, directory)
            print("ok", test.__name__)


if __name__ == "__main__":
    main()
