"""A server gives memory back to the system after large answers stop coming.

Usage: python test/python/test_memory_after_large_answers.py DUCKDB_BINARY QUACKAPI_EXTENSION

Linux with glibc only: elsewhere the allocator decides for itself, and the test passes without looking.
"""

import platform
import sys
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from test_write_conflicts import Shell, free_port

WORKERS = 16
ROWS = 100_000


def resident_megabytes(shell):
    status = Path(f"/proc/{shell.process.pid}/status").read_text()
    return int(status.split("VmRSS:")[1].split()[0]) // 1024


def fetch(url):
    with urllib.request.urlopen(url, timeout=120) as answer:
        return len(answer.read())


def main(binary, extension):
    if platform.system() != "Linux" or platform.libc_ver()[0] != "glibc":
        print("skipped: not glibc")
        return
    port = free_port()
    shell = Shell(
        binary,
        f"LOAD '{extension}';"
        "CREATE ROUTE big GET '/big' AS SELECT range AS id, repeat('x', 100) AS filler "
        f"FROM range({ROWS});"
        "CREATE ROUTE small GET '/small' AS SELECT 1 AS one;"
        f"FROM quackapi_serve({port}, access_log := false, worker_threads := {WORKERS});"
        f"FROM quackapi_wait({port}, 10000);",
    )
    try:
        big = f"http://127.0.0.1:{port}/big"
        small = f"http://127.0.0.1:{port}/small"
        size = fetch(big)
        assert size > 10_000_000, size
        time.sleep(6)
        before = resident_megabytes(shell)
        # Every worker thread answers some, so every thread's share of the memory has grown.
        with ThreadPoolExecutor(WORKERS) as clients:
            assert set(clients.map(fetch, [big] * (WORKERS * 6))) == {size}
        after = resident_megabytes(shell)
        # Large answers have stopped; small ones go on, and nothing else happens for a while.
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            fetch(small)
            time.sleep(0.2)
        settled = resident_megabytes(shell)
        print(f"before {before} MB, after large answers {after} MB, 8 s later {settled} MB")
        assert after - before > 150, "the large answers left too little behind for this test to say anything"
        assert settled - before < (after - before) / 3, (before, after, settled)
        # And a server that gave memory back still answers.
        assert fetch(big) == size
    finally:
        shell.close()


if __name__ == "__main__":
    main(*sys.argv[1:3])
