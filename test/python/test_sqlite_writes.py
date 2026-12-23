"""Requests that write an attached SQLite file at the same time all take effect, or answer 409.

Usage: python test/python/test_sqlite_writes.py DUCKDB_BINARY QUACKAPI_EXTENSION [SQLITE_EXTENSION]

Without SQLITE_EXTENSION, DuckDB downloads its own sqlite extension.
"""

import sqlite3
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path

from test_write_conflicts import Shell, free_port, post


def check(binary, extension, load_sqlite, handler_cache):
    port = free_port()
    with tempfile.TemporaryDirectory() as directory:
        file = Path(directory) / "shop.sqlite"
        with closing(sqlite3.connect(file, isolation_level=None)) as sqlite:
            sqlite.execute("PRAGMA journal_mode = WAL")
            sqlite.execute("CREATE TABLE moves (id INTEGER)")
            sqlite.execute("CREATE TABLE counter (id INTEGER PRIMARY KEY, n INTEGER)")
            sqlite.execute("INSERT INTO counter VALUES (1, 0)")
            shell = Shell(
                binary,
                f"LOAD '{extension}'; {load_sqlite} ATTACH '{file}' AS shop (TYPE sqlite);"
                "CREATE ROUTE moves POST '/moves' AS INSERT INTO shop.moves SELECT i FROM range(100) r(i);"
                "CREATE ROUTE increment POST '/increment' AS UPDATE shop.counter SET n = n + 1 WHERE id = 1;"
                f"FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', handler_cache := {handler_cache});"
                f"FROM quackapi_wait({port}, 10000);",
            )
            try:
                with ThreadPoolExecutor(16) as pool:
                    for path in ("/moves", "/increment"):
                        answers = list(pool.map(lambda _: post(port, path), range(100)))
                        assert {status for status, _ in answers} == {200}, [a for a in answers if a[0] != 200][:3]
                assert sqlite.execute("SELECT count(*) FROM moves").fetchone() == (10000,)
                assert sqlite.execute("SELECT n FROM counter").fetchone() == (100,)

                # A file that stays locked is reported as such, and not as the handler's own error.
                sqlite.execute("BEGIN IMMEDIATE")
                started = time.monotonic()
                status, body = post(port, "/increment")
                assert status == 409 and "database is locked" in body["detail"], (status, body)
                assert 4 < time.monotonic() - started < 15
                sqlite.execute("ROLLBACK")
                assert post(port, "/increment")[0] == 200
                assert sqlite.execute("SELECT n FROM counter").fetchone() == (101,)
            finally:
                shell.close()
    print(f"SQLite writes, handler_cache {handler_cache}: concurrent writes all applied; a held file gave 409")


def main():
    binary, extension, *sqlite_extension = sys.argv[1:]
    extension = str(Path(extension).resolve()).replace("'", "''")
    load_sqlite = (
        f"LOAD '{Path(sqlite_extension[0]).resolve()}';" if sqlite_extension else "INSTALL sqlite; LOAD sqlite;"
    )
    # The handler cache runs a repeat request's statement on a path of its own.
    for handler_cache in ("true", "false"):
        check(binary, extension, load_sqlite, handler_cache)


if __name__ == "__main__":
    main()
