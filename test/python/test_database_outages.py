"""Routes over an attached Postgres database that restarts, hangs, or changes its tables.

Usage: QUACKAPI_TEST_PG_DSN=... python test/python/test_database_outages.py DUCKDB_BINARY QUACKAPI_EXTENSION
                                                                            [POSTGRES_EXTENSION]

The DSN is a URL. Without POSTGRES_EXTENSION, DuckDB downloads its own postgres extension.
"""

import http.client
import json
import os
import socket
import sys
import threading
import time
from pathlib import Path
from urllib.parse import urlsplit

from test_background_jobs import App


class Between:
    """Stands between the server and Postgres. While it is `quiet`, nothing gets through and nothing ends."""

    def __init__(self, host, port):
        self.target = (host, port)
        self.heard = threading.Event()
        self.heard.set()
        self.open = []
        self.listener = socket.create_server(("127.0.0.1", 0), backlog=300)
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            client, _ = self.listener.accept()
            behind = socket.create_connection(self.target)
            self.open += [client, behind]
            for source, target in ((client, behind), (behind, client)):
                threading.Thread(target=self.copy, args=(source, target), daemon=True).start()

    def copy(self, source, target):
        try:
            while data := source.recv(65536):
                self.heard.wait()
                target.sendall(data)
        except OSError:
            pass
        for side in (source, target):
            try:
                side.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def cut(self):
        for side in self.open:
            try:
                side.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.open.clear()


def get(app, path, timeout=60):
    connection = http.client.HTTPConnection("127.0.0.1", app.port, timeout=timeout)
    try:
        connection.request("GET", path)
        response = connection.getresponse()
        return response.status, json.loads(response.read())
    finally:
        connection.close()


def at_once(count, work):
    answers = []
    threads = [threading.Thread(target=lambda: answers.append(work()), daemon=True) for _ in range(count)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    return answers


def in_postgres(app, sql):
    app.sql(f"CALL postgres_execute('straight', {quoted(sql)});")


def quoted(text):
    return "'" + text.replace("'", "''") + "'"


def test_restart(app, between):
    """All connections die while they wait. No reader notices, however the route is written and how seldom it is used."""
    wanted = [{"id": 1, "size": 10}, {"id": 2, "size": 20}]
    for path in ("/table", "/call", "/rows"):
        for pause in (0, 1.2):  # The parameters of a route over an attached table are remembered for a second.
            answers = at_once(12, lambda path=path: get(app, path))
            assert all(answer == (200, wanted) for answer in answers), answers
            between.cut()
            time.sleep(pause)
            answers = [get(app, path) for _ in range(12)]
            assert all(answer == (200, wanted) for answer in answers), (path, pause, answers)


def wait_for_first_row(app, expected, seconds):
    deadline = time.monotonic() + seconds
    while True:
        status, rows = get(app, "/table")
        if status == 200 and rows[0] == expected:
            return
        assert time.monotonic() < deadline, (status, rows)
        time.sleep(1)


def test_changed_tables(app, _):
    """DuckDB remembers the columns of an attached table for good. A server must not."""
    in_postgres(app, "ALTER TABLE qo_items RENAME COLUMN size TO length")
    wait_for_first_row(app, {"id": 1, "length": 10}, 10)
    # The same number of bytes, which would be read as another number.
    in_postgres(app, "ALTER TABLE qo_items ALTER COLUMN length TYPE double precision")
    wait_for_first_row(app, {"id": 1, "length": 10.0}, 45)


def test_hanging(app, between):
    """Postgres takes connections and says nothing. Routes that do not need it go on."""
    between.heard.clear()
    statuses = []

    def ask():
        for _ in range(20):
            statuses.append(get(app, "/call", 120)[0])

    clients = [threading.Thread(target=ask, daemon=True) for _ in range(160)]
    for client in clients:
        client.start()
    time.sleep(9)
    for path in ("/local", "/health", "/local"):
        started = time.monotonic()
        assert get(app, path, 10)[0] == 200
        assert time.monotonic() - started < 3, "a hanging database holds up other routes"
    assert 503 in statuses, statuses
    between.heard.set()
    for client in clients:
        client.join(60)
        assert not client.is_alive(), "a request did not end"
    deadline = time.monotonic() + 20
    while get(app, "/call")[0] != 200:
        assert time.monotonic() < deadline, "the route did not come back"
        time.sleep(0.5)


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    dsn = urlsplit(os.environ["QUACKAPI_TEST_PG_DSN"])
    between = Between(dsn.hostname, dsn.port or 5432)
    direct = dsn.geturl()
    through = dsn._replace(netloc=f"{dsn.netloc.rpartition('@')[0]}@127.0.0.1:{between.port}").geturl()
    load = f"LOAD '{Path(sys.argv[3]).resolve()}';" if len(sys.argv) > 3 else "INSTALL postgres; LOAD postgres;"
    app = App(
        binary,
        extension,
        ":memory:",
        f"""
{load}
ATTACH '{direct}' AS straight (TYPE postgres);
CALL postgres_execute('straight', 'DROP TABLE IF EXISTS qo_items');
CALL postgres_execute('straight', 'CREATE TABLE qo_items AS SELECT i AS id, i * 10::BIGINT AS size FROM generate_series(1, 2) i');
ATTACH '{through}' AS pg (TYPE postgres);
CREATE ROUTE local GET '/local' AS SELECT 1 AS n;
CREATE ROUTE tab GET '/table' AS SELECT * FROM pg.public.qo_items ORDER BY id;
CREATE ROUTE call GET '/call' AS SELECT * FROM postgres_query('pg', 'SELECT * FROM qo_items ORDER BY id');
CREATE ROUTE rows GET '/rows' WITH (stream := true) AS SELECT * FROM pg.public.qo_items ORDER BY id;
""",
    )
    failed = 0
    for test in (test_restart, test_changed_tables, test_hanging):
        started = time.monotonic()
        try:
            test(app, between)
            print("ok", test.__name__, f"{time.monotonic() - started:.1f} s", flush=True)
        except Exception as error:  # noqa: BLE001 - the others are run all the same
            failed += 1
            print("FAILED", test.__name__, repr(error)[:1500], flush=True)
            between.heard.set()
    if app.process.poll() is None:
        in_postgres(app, "DROP TABLE qo_items")
        app.kill()
    sys.exit(failed > 0)


if __name__ == "__main__":
    main()
