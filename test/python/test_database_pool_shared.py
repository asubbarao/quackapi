"""Routes that keep their Postgres connections leave the pool usable for every other route.

Usage: python test/python/test_database_pool_shared.py DUCKDB_BINARY QUACKAPI_EXTENSION [POSTGRES_EXTENSION]

Needs QUACKAPI_TEST_PG_DSN; without it the test passes without looking.
Without POSTGRES_EXTENSION, DuckDB downloads its own postgres extension.
"""

import os
import sys
from concurrent.futures import ThreadPoolExecutor

from test_write_conflicts import Shell, free_port, send

WORKERS = 8


def main(binary, extension, postgres_extension=None):
    dsn = os.environ.get("QUACKAPI_TEST_PG_DSN")
    if not dsn:
        print("skipped: QUACKAPI_TEST_PG_DSN is not set")
        return
    load = f"LOAD '{postgres_extension}';" if postgres_extension else "INSTALL postgres; LOAD postgres;"
    port = free_port()
    shell = Shell(
        binary,
        f"LOAD '{extension}'; {load} ATTACH '{dsn}' AS pg (TYPE postgres);"
        "CALL postgres_execute('pg', 'DROP TABLE IF EXISTS quackapi_pool_shared');"
        "CALL postgres_execute('pg', 'CREATE TABLE quackapi_pool_shared (id INT PRIMARY KEY, n INT)');"
        "CALL postgres_execute('pg', 'INSERT INTO quackapi_pool_shared VALUES (1, 10)');"
        "CALL postgres_clear_cache();"
        # One postgres_query call: its connections wait for the next request without going back to the pool.
        "CREATE ROUTE kept GET '/kept/:id' AS SELECT * FROM postgres_query('pg', "
        "'SELECT id, n FROM quackapi_pool_shared WHERE id = $1', params := row($id::INTEGER));"
        # Planned by DuckDB: its connections come from the pool, and only from there.
        "CREATE ROUTE planned GET '/planned/:id' AS SELECT id, n FROM pg.quackapi_pool_shared WHERE id = $id;"
        f"FROM quackapi_serve({port}, access_log := false, worker_threads := {WORKERS});"
        f"FROM quackapi_wait({port}, 10000);",
    )
    try:
        row = (200, [{"id": 1, "n": 10}])

        def many(path, count):
            with ThreadPoolExecutor(WORKERS) as clients:
                answers = list(clients.map(lambda _: send(port, "GET", path, b""), range(count)))
            assert answers == [row] * count, answers[:3]

        def opened():
            """How many times the pool had no connection to hand out and opened one."""
            return int(shell.run("SELECT cache_misses FROM postgres_configure_pool() WHERE catalog_name = 'pg';")[0])

        many("/planned/1", 40)
        many("/kept/1", 200)
        before = opened()
        many("/planned/1", 200)
        after = opened()
        print(f"connections opened for 200 planned requests after the kept route ran: {after - before}")
        # A few may still be new; one for every request means the kept route holds the whole pool.
        assert after - before <= 2 * WORKERS, (before, after)
    finally:
        shell.run("CALL postgres_execute('pg', 'DROP TABLE IF EXISTS quackapi_pool_shared');")
        shell.close()


if __name__ == "__main__":
    main(*sys.argv[1:4])
