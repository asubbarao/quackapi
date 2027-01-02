"""A body of many JSON (or form) fields whose names all collide in the case-insensitive
hash must not turn field extraction into O(n^2) work. Regression test for a remote CPU
denial of service: ~32k colliding keys took ~100s (ASan) before the fix, <1s after.

Usage: python test/python/test_body_field_collisions.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import socket
import subprocess
import sys
import time

PORT = 29381
# 15 block-pairs; every one of the 2^15 concatenations collides to a single CIHash bucket.
PAIRS = [
    ("ps7hd", "tfadd"),
    ("kxvvg", "d7j7z"),
    ("4dlhl", "0upno"),
    ("81rek", "xt90o"),
    ("0vq9o", "0zvck"),
    ("6kfxr", "6gifn"),
    ("k96zg", "o8u9c"),
    ("azukc", "xxjiq"),
    ("0ixl2", "ap2zr"),
    ("1ii9m", "1qmsu"),
    ("0m5xn", "0i8fj"),
    ("gt2pb", "rvlr5"),
    ("jr3y5", "t3n9h"),
    ("xvqvy", "xrtdu"),
    ("8y6qp", "0vuu8"),
]
# Comfortably above the fixed time (well under 1s) and below the broken time (tens of
# seconds, uninterruptible). The extraction runs before any query deadline.
LIMIT_SECONDS = 15

SETUP = """
SET threads = 2;
CREATE ROUTE fields POST '/fields' AS SELECT $a::INTEGER AS a, $b::INTEGER AS b;
"""


def colliding_keys():
    keys = []
    for i in range(1 << len(PAIRS)):
        keys.append("".join(PAIRS[b][(i >> b) & 1] for b in range(len(PAIRS))))
    return keys


def post(path, body, content_type):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=LIMIT_SECONDS + 10)
    connection.request("POST", path, body, {"Content-Type": content_type})
    response = connection.getresponse()
    response.read()
    connection.close()
    return response.status


def main():
    binary, extension = sys.argv[1:3]
    server = subprocess.Popen(
        [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        text=True,
    )
    try:
        load = "" if extension == "-" else f"LOAD '{extension}';"
        server.stdin.write(
            f"{load}\n{SETUP}\nFROM quackapi_serve({PORT}, block := false, "
            "access_log := false, max_request_bytes := 200000000);\n"
        )
        server.stdin.flush()
        for _ in range(100):
            try:
                http.client.HTTPConnection("127.0.0.1", PORT, timeout=1).request("GET", "/health")
                break
            except (ConnectionError, socket.timeout, OSError):
                time.sleep(0.1)

        keys = colliding_keys()
        json_body = "{" + ",".join(f'"{k}":0' for k in keys) + "}"
        form_body = "&".join(f"{k}=0" for k in keys)

        for name, body, content_type in [
            ("json", json_body, "application/json"),
            ("form", form_body, "application/x-www-form-urlencoded"),
        ]:
            start = time.monotonic()
            status = post("/fields", body, content_type)
            elapsed = time.monotonic() - start
            assert elapsed < LIMIT_SECONDS, f"{name}: {len(keys)} colliding fields took {elapsed:.1f}s"
            assert status in (200, 422), f"{name}: unexpected {status}"
            assert server.poll() is None, f"{name}: the server ended"
        print("Body field collisions: OK")
    finally:
        server.kill()
        server.wait()


if __name__ == "__main__":
    main()
