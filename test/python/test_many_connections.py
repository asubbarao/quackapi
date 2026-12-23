"""Check that open streams and slow queries do not use up the threads that answer everyone else.

Usage: python test/python/test_many_connections.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import subprocess
import sys
import time
from pathlib import Path

PORT, LIMITED_PORT = 29374, 29375
STREAMS, SLOW = 200, 60
SETUP = """
CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE slow GET '/slow' AS SELECT count(*) AS n FROM range(100000000000) t(i) WHERE hash(i) = 1;
CREATE STREAM ticks GET '/ticks' WITH (interval='1s') AS SELECT 1 AS tick;
"""


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def request(path, port=PORT):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    connection.request("GET", path)
    return connection


def threads(pid):
    return len(list(Path(f"/proc/{pid}/task").iterdir()))


def main():
    binary, extension = sys.argv[1:3]
    server = subprocess.Popen(
        [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    try:
        server.stdin.write(
            f"LOAD '{extension}';\n{SETUP}\nFROM quackapi_serve({PORT}, access_log := false);\n"
            f"FROM quackapi_serve({LIMITED_PORT}, access_log := false, worker_threads := 1, max_streams := 2);\n"
        )
        server.stdin.flush()
        for _ in range(100):
            try:
                request("/hello", LIMITED_PORT).getresponse().read()
                break
            except ConnectionError:
                time.sleep(0.1)
        request("/hello").getresponse().read()
        before = threads(server.pid) if sys.platform == "linux" else 0

        streams = [request("/ticks") for _ in range(STREAMS)]
        for stream in streams:
            check(stream.getresponse().status == 200, "every stream opens")
        check(request("/hello").getresponse().status == 200, "answers beside the streams")
        for stream in streams:
            stream.close()

        slow = [request("/slow") for _ in range(SLOW)]
        time.sleep(1)
        check(request("/hello").getresponse().status == 200, "answers beside the slow queries")

        # max_streams is a limit, a set worker_threads is exact, and a stream does not count as a worker.
        limited = [request("/ticks", LIMITED_PORT) for _ in range(2)]
        check([stream.getresponse().status for stream in limited] == [200, 200], "streams within max_streams")
        check(request("/ticks", LIMITED_PORT).getresponse().status == 503, "a stream past max_streams")
        check(request("/hello", LIMITED_PORT).getresponse().status == 200, "one worker beside two streams")

        for connection in limited:
            connection.close()
        for number in range(1, SLOW + 200):
            server.stdin.write("SELECT quackapi_cancel_request(request_id) FROM quackapi_active_requests();\n")
            server.stdin.flush()
            time.sleep(0.1)
            request("/hello").getresponse().read()
            if not before or threads(server.pid) <= before:
                break
        check(not before or threads(server.pid) <= before, f"{threads(server.pid)} threads left, {before} before")
        check(all(connection.getresponse().status == 503 for connection in slow), "cancelled queries")
    finally:
        server.kill()
        server.wait()
    print(f"Many connections: {STREAMS} streams and {SLOW} slow queries at once: ok")


if __name__ == "__main__":
    main()
