"""A route that is one sqlite_query call keeps the SQLite file open between requests, and nobody can tell.

Usage: python test/python/test_sqlite_open_files.py DUCKDB_BINARY QUACKAPI_EXTENSION [SQLITE_EXTENSION]

Without SQLITE_EXTENSION, DuckDB downloads its own sqlite extension.
"""

import os
import sqlite3
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path

from test_write_conflicts import Shell, free_port, send


def open_handles(shell, file):
    """How many times the server process has the SQLite file itself open."""
    directory = Path(f"/proc/{shell.process.pid}/fd")
    return sum(1 for entry in directory.iterdir() if os.path.realpath(entry) == os.path.realpath(file))


def check(binary, extension, load_sqlite, keep):
    port = free_port()
    with tempfile.TemporaryDirectory() as directory:
        file = Path(directory) / "shop.sqlite"
        other_file = Path(directory) / "other.sqlite"
        with closing(sqlite3.connect(other_file, isolation_level=None)) as other:
            other.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, n INTEGER)")
            other.execute("INSERT INTO items VALUES (1, -1)")
        with closing(sqlite3.connect(file, isolation_level=None)) as sqlite:
            sqlite.execute("PRAGMA journal_mode = WAL")
            sqlite.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, n INTEGER)")
            sqlite.execute("INSERT INTO items VALUES (1, 10), (2, 0)")
            sqlite.execute("CREATE TABLE numbers (n INTEGER)")
            sqlite.executemany("INSERT INTO numbers VALUES (?)", [(n,) for n in range(400)])
            shell = Shell(
                binary,
                f"LOAD '{extension}'; {load_sqlite} ATTACH '{file}' AS shop (TYPE sqlite);"
                f"SET GLOBAL quackapi_keep_database_sessions = {keep};"
                "CREATE ROUTE item GET '/items/:id' AS SELECT id::BIGINT AS id, n::BIGINT AS n FROM "
                "sqlite_query('shop', 'SELECT id, n FROM items WHERE id = ?1', params := row($id::BIGINT));"
                "CREATE ROUTE more PUT '/items/:id' AS SELECT n::BIGINT AS n FROM sqlite_query('shop', "
                "'UPDATE items SET n = n + 1 WHERE id = ?1 RETURNING n', params := row($id::BIGINT));"
                "CREATE ROUTE again POST '/items/:id' AS SELECT * FROM sqlite_query('shop', "
                "'INSERT INTO items VALUES (?1, 0) RETURNING id', params := row($id::BIGINT));"
                "CREATE ROUTE slow GET '/slow' TIMEOUT 1 AS SELECT * FROM sqlite_query('shop', "
                "'SELECT a.n FROM numbers a, numbers b, numbers c');"
                f"FROM quackapi_serve({port}, access_log := false, http_client := 'httplib');"
                f"FROM quackapi_wait({port}, 10000);",
            )
            try:
                # The first request to a handler plans it; the later ones are the ones this is about.
                for _ in range(3):
                    assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": 10}])
                assert (open_handles(shell, file) > 0) == (keep == "true"), open_handles(shell, file)

                # What another process writes is in the next answer, and the waiting file is in nobody's way.
                sqlite.execute("BEGIN IMMEDIATE")
                sqlite.execute("UPDATE items SET n = 11 WHERE id = 1")
                sqlite.execute("COMMIT")
                assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": 11}])
                sqlite.execute("CREATE TABLE notes (id INTEGER, text TEXT)")
                sqlite.execute("INSERT INTO notes VALUES (1, 'new table')")
                shell.run(
                    "CREATE ROUTE notes GET '/notes' AS SELECT * FROM sqlite_query('shop', 'SELECT id, text FROM notes');"
                )
                for _ in range(3):
                    assert send(port, "GET", "/notes", b"") == (200, [{"id": "1", "text": "new table"}])

                # A write is in the file when its answer arrives, every one of them once.
                for expected in (1, 2, 3):
                    assert send(port, "PUT", "/items/2", b"") == (200, [{"n": expected}])
                    assert sqlite.execute("SELECT n FROM items WHERE id = 2").fetchone() == (expected,)
                with ThreadPoolExecutor(16) as pool:
                    answers = list(pool.map(lambda _: send(port, "PUT", "/items/2", b""), range(200)))
                assert {status for status, _ in answers} == {200}, [a for a in answers if a[0] != 200][:3]
                assert sorted(body[0]["n"] for _, body in answers) == list(range(4, 204))
                assert sqlite.execute("SELECT n FROM items WHERE id = 2").fetchone() == (203,)

                # Writers wait for each other and for another process that writes, and none is turned away.
                sqlite.execute("BEGIN IMMEDIATE")
                with ThreadPoolExecutor(8) as pool:
                    waiting = [pool.submit(send, port, "PUT", "/items/2", b"") for _ in range(8)]
                    time.sleep(0.3)
                    sqlite.execute("COMMIT")
                    answers = [answer.result() for answer in waiting]
                assert {status for status, _ in answers} == {200}, answers
                assert sorted(body[0]["n"] for _, body in answers) == list(range(204, 212))
                assert send(port, "GET", "/items/2", b"") == (200, [{"id": 2, "n": 211}])

                # A statement that fails leaves nothing behind for the requests after it.
                for _ in range(3):
                    assert send(port, "POST", "/items/1", b"")[0] >= 400
                    assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": 11}])
                assert sqlite.execute("SELECT count(*) FROM items").fetchone() == (2,)

                # A deadline ends a statement on a kept file as it does any other.
                for _ in range(3):
                    started = time.monotonic()
                    assert send(port, "GET", "/slow", b"")[0] == 504
                    assert time.monotonic() - started < 3

                # A new file that takes the place of the old one is read at once, as after a nightly export.
                assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": 11}])
                replacement = Path(directory) / "replacement.sqlite"
                with closing(sqlite3.connect(replacement, isolation_level=None)) as new:
                    new.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, n INTEGER)")
                    new.execute("INSERT INTO items VALUES (1, 77)")
                for suffix in ("-wal", "-shm"):
                    Path(f"{file}{suffix}").unlink(missing_ok=True)
                os.replace(replacement, file)
                for _ in range(3):
                    assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": 77}])

                # Another file attached under the name is the one that answers.
                shell.run(f"DETACH shop; ATTACH '{other_file}' AS shop (TYPE sqlite);")
                for _ in range(3):
                    assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": -1}])
                assert open_handles(shell, file) == 0

                # Nobody has to ask for a detached file for it to be closed.
                shell.run("DETACH shop;")
                for _ in range(100):
                    if open_handles(shell, other_file) == 0:
                        break
                    time.sleep(0.1)
                assert open_handles(shell, other_file) == 0
                shell.run(f"ATTACH '{other_file}' AS shop (TYPE sqlite);")
                assert send(port, "GET", "/items/1", b"") == (200, [{"id": 1, "n": -1}])

                # A stopped server holds no file open, and the database can go.
                shell.run(f"FROM quackapi_stop({port});")
                assert open_handles(shell, other_file) == 0
                assert shell.run("DETACH shop; SELECT 'detached';") == ["detached"]
            finally:
                shell.close()
    print(
        f"SQLite file kept open ({keep}): answers, outside writes, own writes, failures, detach and stop are as without"
    )


def main():
    binary, extension, *sqlite_extension = sys.argv[1:]
    extension = str(Path(extension).resolve()).replace("'", "''")
    load_sqlite = (
        f"LOAD '{Path(sqlite_extension[0]).resolve()}';" if sqlite_extension else "INSTALL sqlite; LOAD sqlite;"
    )
    for keep in ("true", "false"):
        check(binary, extension, load_sqlite, keep)


if __name__ == "__main__":
    main()
