"""quackapi_serve(reload := …) and quackapi_load(): the API follows its SQL file while it serves.

Fifty reloads under load must fail no request, drop no connection and mix no two versions of the file. After that the
file is saved in the ways editors do it, broken, removed and brought back.

Usage: python test/python/test_reload.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

DUCKDB, EXTENSION = sys.argv[1], str(Path(sys.argv[2]).resolve())
RELOADS, CLIENTS = 50, 16


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def app(version, port, file, more=""):
    """The version is in the text of a route, a macro, a view and two middlewares, which must always agree."""
    return f"""LOAD '{EXTENSION}';
CREATE TABLE IF NOT EXISTS visits (n INTEGER);
INSERT INTO visits VALUES (1);
CREATE MACRO in_macro() AS {version};
CREATE VIEW in_view AS SELECT {version} AS n;
CREATE ROUTE version GET '/version' AS SELECT {version} AS a, in_macro() AS b, (SELECT n FROM in_view) AS c;
CREATE MIDDLEWARE one AFTER AS SELECT true AS allow, 'X-One' AS header_name, in_macro()::VARCHAR AS header_value;
CREATE MIDDLEWARE two AFTER AS SELECT true AS allow, 'X-Two' AS header_name, '{version}' AS header_value;
CREATE ROUTE visits GET '/visits' AS SELECT count(*) AS n FROM visits;
CREATE ROUTE state GET '/state' AS SELECT loads, error, error_line, watched FROM quackapi_reloads();
CREATE ROUTE deploy POST '/deploy' AS SELECT action, name FROM quackapi_load('{file}');
CREATE STREAM ticks GET '/ticks' WITH (interval = '100ms') AS SELECT now() AS at;
{more}
FROM quackapi_serve({port}, reload := '{file}', http_client := 'httplib', access_log := false, block := true);
"""


class Client:
    """One connection. Once open it is never opened again, so a connection that the server drops is a failure."""

    def __init__(self, port):
        self.connection = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        self.connection.connect()
        self.connection.auto_open = 0

    def call(self, method, path):
        self.connection.request(method, path)
        response = self.connection.getresponse()
        return response.status, response.read().decode(), response.headers

    def version(self):
        status, body, headers = self.call("GET", "/version")
        check(status == 200, f"/version answered {status} {body}")
        row = json.loads(body)[0]
        seen = {row["a"], row["b"], row["c"], int(headers["X-One"]), int(headers["X-Two"])}
        check(len(seen) == 1, f"one answer came from two versions of the file: {row} {headers}")
        return seen.pop()


class Server:
    def __init__(self, folder):
        self.port, self.file, self.log = free_port(), folder / "app.sql", folder / "log.txt"
        self.file.write_text(self.app(0))
        with self.log.open("w") as log:
            self.process = subprocess.Popen(
                [DUCKDB, "-unsigned", "-no-agent", str(folder / "app.duckdb"), "-f", str(self.file)],
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=log,
            )
        for _ in range(300):
            check(self.process.poll() is None, f"the server did not start: {self.log.read_text()}")
            try:
                self.client = Client(self.port)
                return
            except OSError:
                time.sleep(0.1)
        check(False, "the server did not start within 30 seconds")

    def app(self, version, more=""):
        return app(version, self.port, self.file, more)

    def state(self):
        return json.loads(self.client.call("GET", "/state")[1])[0]

    def wait(self, true, what):
        for _ in range(200):
            if true():
                return
            time.sleep(0.05)
        check(False, f"{what}\n{self.log.read_text()}")

    def shows(self, version, what):
        self.wait(lambda: self.client.version() == version, what)


def replace(file, text):
    """Saves as most editors do, so that nobody can read half of it."""
    new = file.with_suffix(".tmp")
    new.write_text(text)
    os.replace(new, file)


def under_load(server):
    """Returns how many requests were answered while the API was loaded RELOADS times."""
    stop = threading.Event()

    def visitor():
        client, last, count = Client(server.port), 0, 0
        while not stop.is_set():
            version = client.version()
            check(version >= last, f"version {last} was followed by {version}")
            last, count = version, count + 1
        return count

    ticks = Client(server.port)
    ticks.connection.request("GET", "/ticks")
    stream = ticks.connection.getresponse()
    stream.readline()
    deployer = Client(server.port)
    with ThreadPoolExecutor(CLIENTS) as pool:
        visitors = [pool.submit(visitor) for _ in range(CLIENTS)]
        try:
            for version in range(1, RELOADS + 1):
                replace(server.file, server.app(version))
                status, body, _ = deployer.call("POST", "/deploy")
                check(status == 200, f"reload {version} answered {status} {body}")
                check(deployer.version() == version, "the request after a load did not see the new API")
        finally:
            stop.set()
        count = sum(each.result() for each in visitors)
    since = time.monotonic()
    while time.monotonic() - since < 1:
        check(stream.readline(), "a stream that did not change ended")
    ticks.connection.close()
    return count


def deploys_at_once(server):
    replace(server.file, server.app(RELOADS + 1))
    clients = [Client(server.port) for _ in range(8)]
    with ThreadPoolExecutor(8) as pool:
        answers = list(pool.map(lambda each: each.call("POST", "/deploy")[0], clients))
    check(set(answers) == {200}, f"eight deploys at once answered {answers}")
    server.client = clients[0]
    check(server.client.version() == RELOADS + 1, "eight deploys at once did not load the file")


def saved_by_an_editor(server):
    replace(server.file, server.app(100))
    server.shows(100, "a file that was put in place of the old one was not loaded")
    with server.file.open("w") as file:
        text = server.app(101)
        file.write(text[:300])
        file.flush()
        time.sleep(0.05)
        file.write(text[300:])
    server.shows(101, "a file that was written in two parts was not loaded")
    # Twice within a second, with as many bytes.
    for first, second in ((98, 99), (100, 101)):
        time.sleep(1 - time.time() % 1)
        server.file.write_text(server.app(first))
        server.shows(first, "a file that was written over was not loaded")
        server.file.write_text(server.app(second))
        server.shows(second, "the second save within a second was not loaded")


def mistakes(server):
    printed = lambda: server.log.read_text().count("quackapi: the API stays as it was")
    before, loads = printed(), server.state()["loads"]
    replace(server.file, server.app(102, "\nCREATE ROUTE wrong GET '/wrong' AS\nSELECT nothing FROM visits;"))
    line = server.file.read_text().splitlines().index("SELECT nothing FROM visits;") + 1
    server.wait(lambda: printed() > before, "a mistake was not printed")
    log = server.log.read_text()
    check(f"app.sql:{line}: " in log and "nothing" in log, f"the message does not say where the mistake is: {log}")
    state = server.state()
    check(state["loads"] == loads and state["error_line"] == line, f"quackapi_reloads() says {state}")
    check(server.client.version() == 101, "a file with a mistake was loaded")
    os.utime(server.file)
    time.sleep(1.5)
    check(printed() == before + 1, "the same mistake was printed twice")
    status, body, _ = server.client.call("POST", "/deploy")
    check(status >= 500 and "app.sql" not in body and "SELECT" not in body, f"a client was told {status} {body}")

    replace(server.file, server.app(102).replace("CREATE ROUTE visits GET", "-- CREATE ROUTE visits GET"))
    server.shows(102, "the file without the mistake was not loaded")
    check(server.client.call("GET", "/visits")[0] == 404, "a route that is gone from the file still answers")

    server.file.unlink()
    server.wait(lambda: server.state()["error"], "a missing file was not noticed")
    check(server.client.version() == 102, "a missing file took the API away")
    replace(server.file, server.app(103))
    server.shows(103, "the file was not loaded when it came back")
    check(server.client.call("GET", "/visits")[1] == '[{"n":1}]', "a reload ran an INSERT")
    check(server.state()["error"] is None, "the error stayed after a load that worked")


def lanes(server):
    """What waits in a lane goes on waiting in the changed one, and what runs in a dropped one runs to its end."""
    client = lambda path: Client(server.port).call("GET", path)
    routes = """
CREATE TABLE IF NOT EXISTS shots (n INTEGER);
CREATE ROUTE hold GET '/hold' TIMEOUT '30s' AS
  SELECT quackapi_selfdispatch('SELECT sleep_ms($ms)', params := {ms: $ms}, lane := $lane).status AS s;
CREATE ROUTE lanes GET '/lanes' AS SELECT name, running, waiting FROM quackapi_lanes() ORDER BY name;
CREATE ROUTE enqueue GET '/enqueue' AS SELECT quackapi_enqueue('gun', 'INSERT INTO shots VALUES (1)') AS id;
CREATE ROUTE shots GET '/shots' AS SELECT count(*) AS n FROM shots;
"""
    made = lambda version, limits: server.app(
        version,
        routes
        + "".join(f"\nCREATE LANE {name} WITH (at_once = {limit});" for name, limit in limits.items())
        + (f"\nCREATE QUEUE gun WITH (run = 'sql', lane = 'one');" if "one" in limits else ""),
    )
    now = lambda: json.loads(client("/lanes")[1])
    replace(server.file, made(200, {"one": 1, "two": 1}))
    server.shows(200, "a file with lanes was not loaded")
    with ThreadPoolExecutor(8) as pool:
        first = pool.submit(client, "/hold?lane=one&ms=4000")
        server.wait(lambda: now()[0]["running"] == 1, "the first did not get its turn")
        second = pool.submit(client, "/hold?lane=one&ms=1")
        server.wait(lambda: now()[0]["waiting"] == 1, "the second does not wait")
        replace(server.file, made(201, {"one": 2, "two": 1}))
        check(second.result()[:2] == (200, '[{"s":200}]'), f"who waited got {second.result()}")
        check(not first.done(), "the changed lane did not let the second in before the first had ended")
        server.shows(201, "a changed lane was not loaded")
        check(first.result()[:2] == (200, '[{"s":200}]'), f"who ran got {first.result()}")

        client("/enqueue")
        server.wait(lambda: client("/shots")[1] == '[{"n":1}]', "the queue of the file did not run its job")

        old = pool.submit(client, "/hold?lane=two&ms=1500")
        server.wait(lambda: now()[1]["running"] == 1, "the lane did not start it")
        waiting = pool.submit(client, "/hold?lane=two&ms=1")
        server.wait(lambda: now()[1]["waiting"] == 1, "the lane has nobody waiting")
        replace(server.file, made(202, {"one": 2}))
        server.shows(202, "a file without the lane was not loaded")
        check([lane["name"] for lane in now()] == ["one"], f"the lane is still there: {now()}")
        for each in (old, waiting):
            check(each.result()[:2] == (200, '[{"s":200}]'), f"in the dropped lane: {each.result()}")
    status, body, _ = client("/hold?lane=two&ms=1")
    check(status >= 400 and "SELECT" not in body, f"a dropped lane answers {status} {body}")
    replace(server.file, server.app(203))
    server.shows(203, "the file without lanes and queues was not loaded")


def main():
    with tempfile.TemporaryDirectory() as folder:
        server = Server(Path(folder))
        try:
            check(server.client.version() == 0 and server.state()["watched"], "the file is not watched")
            count = under_load(server)
            deploys_at_once(server)
            saved_by_an_editor(server)
            mistakes(server)
            lanes(server)
            replace(server.file, server.app(104))
            server.process.send_signal(signal.SIGTERM)
            started = time.monotonic()
            code = server.process.wait(timeout=30)
            check(code in (0, -signal.SIGTERM) and time.monotonic() - started < 10, f"the server ended with {code}")
        finally:
            if server.process.poll() is None:
                server.process.kill()
                server.process.wait()
    print(f"{RELOADS} reloads under load: {count} requests answered, none failed and none saw two versions")


if __name__ == "__main__":
    main()
