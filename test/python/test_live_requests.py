"""Check what a busy server says about itself, and that a running request can be cancelled.

Usage: python test/python/test_live_requests.py DUCKDB_BINARY QUACKAPI_EXTENSION

The SQL runs in the server's own shell, so it answers even when every worker is busy.
"""

import json
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

PORT = 29371
SLOW = "SELECT count(*) AS n FROM range(100000000000) t(i) WHERE hash(i) = 1"


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class Shell:
    def __init__(self, binary):
        self.process = subprocess.Popen(
            [binary, "-unsigned", "-no-agent", "-init", "/dev/null", "-jsonlines", ":memory:"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )

    def query(self, sql):
        """The rows of `sql` as dictionaries."""
        self.process.stdin.write(f"{sql};\nSELECT 1 AS end_of_answer;\n")
        self.process.stdin.flush()
        rows = []
        for line in self.process.stdout:
            if line.startswith("{"):
                row = json.loads(line)
                if "end_of_answer" in row:
                    return rows
                rows.append(row)
        raise RuntimeError("The shell ended")

    def until(self, sql, accept, message):
        deadline = time.monotonic() + 10
        while True:
            rows = self.query(sql)
            if accept(rows):
                return rows
            check(time.monotonic() < deadline, f"{message}: {rows}")
            time.sleep(0.05)


class Request(threading.Thread):
    """One GET in the background."""

    def __init__(self, path, request_id):
        super().__init__(daemon=True)
        self.path, self.request_id, self.status, self.body = path, request_id, None, b""
        self.start()

    def run(self):
        request = urllib.request.Request(
            f"http://127.0.0.1:{PORT}{self.path}", headers={"X-Request-ID": self.request_id}
        )
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                self.status, self.body = response.status, response.read()
        except urllib.error.HTTPError as error:
            self.status, self.body = error.code, error.read()

    def answer(self):
        self.join(15)
        check(not self.is_alive(), f"{self.request_id} got no answer")
        return self.status, self.body


def in_query(ids):
    return lambda rows: {row["request_id"] for row in rows if row["stage"] == "query"} == set(ids)


def cancel(shell, request_id):
    return shell.query(f"SELECT quackapi_cancel_request('{request_id}') AS cancelled")[0]["cancelled"]


def test_running_request_is_listed_and_cancelled(shell):
    slow = Request("/slow/7", "one")
    (row,) = shell.until("FROM quackapi_active_requests()", in_query(["one"]), "running request")
    expected = {"port": PORT, "method": "GET", "path": "/slow/7", "route_name": "slow", "route_path": "/slow/:id"}
    check({key: row[key] for key in expected} == expected, f"running request: {row}")
    check(row["client_ip"] == "127.0.0.1" and "100000000000" in row["sql"], f"client and SQL: {row}")
    check(row["age_ms"] >= row["stage_ms"] >= 0 and row["cancelled"] is False, f"ages: {row}")
    check(cancel(shell, "nobody") is False, "cancelling an unknown request")
    check(cancel(shell, "one") is True, "cancelling a running request")
    check(slow.answer() == (503, b'{"detail":"Request cancelled"}'), f"answer when cancelled: {slow.answer()}")
    shell.until("FROM quackapi_active_requests()", lambda rows: rows == [], "after the cancelled request")
    check(cancel(shell, "one") is False, "cancelling a finished request")
    check(Request("/hello", "after").answer() == (200, b'[{"msg":"world"}]'), "the worker after a cancelled request")


def test_stream_is_listed_and_cancelled(shell):
    stream = Request("/ticks", "ticker")
    rows = shell.until(
        "FROM quackapi_active_requests()", lambda rows: [row["stage"] for row in rows] == ["streaming"], "stream"
    )
    check(rows[0]["route_name"] == "ticks" and "tick" in rows[0]["sql"], f"stream: {rows}")
    check(shell.query("FROM quackapi_servers()")[0]["streaming_sessions"] == 1, "streaming_sessions")
    check(cancel(shell, "ticker") is True, "cancelling a stream")
    status, body = stream.answer()
    check(status == 200 and b"data:" in body, f"cancelled stream: {status} {body}")
    shell.until("FROM quackapi_servers()", lambda rows: rows[0]["streaming_sessions"] == 0, "stream ended")


def test_full_server(shell):
    ids = ["w1", "w2"]
    running = [Request("/slow/1", i) for i in ids]
    shell.until("FROM quackapi_active_requests()", in_query(ids), "both workers busy")
    waiting = [Request("/hello", f"q{i}") for i in range(3)]
    if sys.platform != "win32":  # there, a connection holds a worker and waiting requests are not counted
        (row,) = shell.until("FROM quackapi_servers()", lambda rows: rows[0]["waiting_requests"] == 3, "waiting")
        check(row["worker_threads"] == 2 and row["busy_workers"] == 2, f"full server: {row}")
        check(row["open_connections"] == 5 and row["rejected_connections"] == 0, f"connections: {row}")
        idle = [socket.create_connection(("127.0.0.1", PORT)) for _ in range(4)]
        shell.until("FROM quackapi_servers()", lambda rows: rows[0]["rejected_connections"] > 0, "rejected")
        check(shell.query("FROM quackapi_servers()")[0]["waiting_requests"] == 3, "silent connections are not waiting")
        for connection in idle:
            connection.close()
    for request_id in ids:
        check(cancel(shell, request_id) is True, f"cancelling {request_id}")
    check([r.answer()[0] for r in running] == [503, 503], "cancelled requests")
    check([r.answer()[0] for r in waiting] == [200] * 3, "requests that waited")
    shell.until(
        "FROM quackapi_servers()",
        lambda rows: (rows[0]["busy_workers"], rows[0]["waiting_requests"]) in ((0, 0), (0, None)),
        "idle again",
    )


def test_route_stats(shell):
    before = shell.query("FROM quackapi_route_stats() WHERE route_name = 'item'")
    check(before == [], f"a route nobody called: {before}")
    for path, status in (("/item/1", 200), ("/item/2", 200), ("/item/x", 422), ("/broken", 500), ("/nope", 404)):
        check(Request(path, "s").answer()[0] == status, path)
    rows = shell.until(
        "FROM quackapi_route_stats()",
        lambda rows: {"item", "broken", None} <= {row["route_name"] for row in rows},
        "statistics",
    )
    stats = {row["route_name"]: row for row in rows}
    item = stats["item"]
    counts = [item[key] for key in ("requests", "client_errors", "server_errors", "requests_total")]
    check(counts == [3, 1, 0, 3] and item["error_rate"] == 0, f"item: {item}")
    check(0 < item["p50_ms"] <= item["p90_ms"] <= item["p99_ms"] <= item["max_ms"], f"percentiles: {item}")
    check(0 < item["window_sec"] <= 65 and item["requests_per_sec"] > 0, f"window: {item}")
    check(stats["broken"]["server_errors"] == 1 and stats["broken"]["error_rate"] == 1, f"broken: {stats['broken']}")
    # /nope, and the / that quackapi_wait() asked for.
    check(stats[None]["client_errors"] == 2, f"requests without a route: {stats[None]}")
    # The cancelled requests were answered with 503.
    check(stats["slow"]["server_errors"] == 3, f"slow: {stats['slow']}")


def main():
    if len(sys.argv) != 3:
        raise SystemExit("Usage: test_live_requests.py DUCKDB_BINARY QUACKAPI_EXTENSION")
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    shell = Shell(sys.argv[1])
    try:
        shell.query(
            f"""LOAD '{extension}';
CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item GET '/item/:id' AS SELECT $id::INTEGER AS id;
CREATE ROUTE broken GET '/broken' AS SELECT error('broken') AS broken;
CREATE ROUTE slow GET '/slow/:id' AS {SLOW};
CREATE STREAM ticks GET '/ticks' WITH (interval = '100ms') AS SELECT 'tick' AS tick;
FROM quackapi_serve({PORT}, host := '127.0.0.1', access_log := false, worker_threads := 2, max_pending_requests := 4)"""
        )
        check(shell.query(f"FROM quackapi_wait({PORT}, 10000)")[0]["ready"], "server did not become ready")
        for test in (
            test_running_request_is_listed_and_cancelled,
            test_stream_is_listed_and_cancelled,
            test_full_server,
            test_route_stats,
        ):
            test(shell)
            print("ok", test.__name__, flush=True)
    finally:
        shell.process.kill()
        shell.process.wait()


if __name__ == "__main__":
    main()
