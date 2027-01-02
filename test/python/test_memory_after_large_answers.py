"""A server gives memory back to the system after large answers and uploads stop coming.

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


def fetch(request):
    with urllib.request.urlopen(request, timeout=120) as answer:
        return len(answer.read())


def upload(url):
    form = (
        b'--B\r\nContent-Disposition: form-data; name="file"; filename="a.bin"\r\n\r\n'
        + b"ab c" * 3_000_000
        + b"\r\n--B--\r\n"
    )
    return urllib.request.Request(url, form, {"Content-Type": "multipart/form-data; boundary=B"})


def check(shell, name, request, small):
    """Memory falls back after `request` was sent by every client at once, while small requests go on."""
    size = fetch(request)
    time.sleep(6)
    before = resident_megabytes(shell)
    # Every worker thread answers some, so every thread's share of the memory has grown.
    with ThreadPoolExecutor(WORKERS) as clients:
        assert set(clients.map(fetch, [request] * (WORKERS * 4))) == {size}
    after = resident_megabytes(shell)
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        fetch(small)
        time.sleep(0.2)
    settled = resident_megabytes(shell)
    print(f"{name}: before {before} MB, after large requests {after} MB, 8 s later {settled} MB")
    assert after - before > 80, "the large requests left too little behind for this test to say anything"
    assert settled - before < (after - before) / 3, (name, before, after, settled)
    # And a server that gave memory back still answers.
    assert fetch(request) == size


def check_busy(shell, request, small):
    """Memory also falls back after a busy moment when one client goes on fetching large answers."""
    fetch(request)
    time.sleep(6)
    before = resident_megabytes(shell)
    with ThreadPoolExecutor(WORKERS) as clients:
        list(clients.map(fetch, [request] * (WORKERS * 4)))
    after = resident_megabytes(shell)
    settled = after
    deadline = time.monotonic() + 80
    while settled - before >= (after - before) / 2 and time.monotonic() < deadline:
        fetch(request)
        for _ in range(5):
            fetch(small)
            time.sleep(0.1)
        settled = min(settled, resident_megabytes(shell))
    print(f"one client goes on: before {before} MB, after large requests {after} MB, then down to {settled} MB")
    assert after - before > 80, "the large requests left too little behind for this test to say anything"
    assert settled - before < (after - before) / 2, (before, after, settled)


def main(binary, extension):
    if platform.system() != "Linux" or platform.libc_ver()[0] != "glibc":
        print("skipped: not glibc")
        return
    port = free_port()
    rows = f"SELECT range AS id, repeat('x', 100) AS filler FROM range({ROWS})"
    shell = Shell(
        binary,
        f"LOAD '{extension}';"
        f"CREATE ROUTE big GET '/big' AS {rows};"
        f"CREATE ROUTE streamed GET '/streamed' FORMAT ndjson WITH (stream := true) AS {rows};"
        "CREATE ROUTE upload POST '/upload' PARAM file UPLOAD WITH (max_request_bytes := 104857600) AS "
        "SELECT $file.size AS bytes;"
        "CREATE ROUTE small GET '/small' AS SELECT 1 AS one;"
        f"FROM quackapi_serve({port}, access_log := false, worker_threads := {WORKERS}, "
        "max_request_bytes := 104857600);"
        f"FROM quackapi_wait({port}, 10000);",
    )
    try:
        root = f"http://127.0.0.1:{port}"
        assert fetch(f"{root}/big") > 10_000_000
        check(shell, "answers", f"{root}/big", f"{root}/small")
        check(shell, "streamed answers", f"{root}/streamed", f"{root}/small")
        check_busy(shell, f"{root}/big", f"{root}/small")
        check(shell, "file uploads", upload(f"{root}/upload"), f"{root}/small")
    finally:
        shell.close()


if __name__ == "__main__":
    main(*sys.argv[1:3])
