"""A blocking quackapi_serve lets running requests finish before it returns, so the process can end safely.

Usage: python test/python/test_stop_under_load.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import signal
import socket
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROUTES = """
CREATE TABLE world AS SELECT range AS id, random() AS r FROM range(10000);
CREATE ROUTE world GET '/world/:id' AS SELECT * FROM world WHERE id = $id::INTEGER;
CREATE ROUTE slow GET '/slow' AS SELECT sleep_ms(1500) IS NULL AS done;
CREATE ROUTE stop POST '/stop' AS FROM quackapi_stop();
"""


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def request(port, method, path):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
    try:
        connection.request(method, path)
        response = connection.getresponse()
        return response.status, response.read().decode()
    finally:
        connection.close()


def load(port, done, counts):
    """Send requests over one kept-alive connection until told to stop."""
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
    while not done.is_set():
        try:
            connection.request("GET", "/world/5")
            connection.getresponse().read()
            counts.append(1)
        except (OSError, http.client.HTTPException):
            connection.close()
            time.sleep(0.01)
    connection.close()


def check(binary, extension, threads, stop):
    ports = [free_port(), free_port()]
    options = "access_log := false, http_client := 'httplib'"
    sql = f"""
LOAD '{extension}';
SET threads = {threads};
{ROUTES}
FROM quackapi_serve({ports[0]}, {options});
FROM quackapi_serve({ports[1]}, {options}, block := true);
"""
    done = threading.Event()
    counts = []
    with (
        subprocess.Popen(
            [binary, "-unsigned", "-c", sql], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
        ) as server,
        ThreadPoolExecutor(33) as pool,
    ):
        try:
            for index in range(32):
                pool.submit(load, ports[index % 2], done, counts)
            deadline = time.monotonic() + 20
            while len(counts) < 500:
                assert server.poll() is None and time.monotonic() < deadline, "The servers did not become ready"
                time.sleep(0.01)
            slow = pool.submit(request, ports[1], "GET", "/slow")
            time.sleep(0.5)
            stop(server, ports[1])
            code = server.wait(timeout=20)
            assert code == 0, f"The server process ended with {code}"
            assert slow.result() == (200, '[{"done":true}]'), slow.result()
        finally:
            done.set()
            if server.poll() is None:
                server.kill()


def main():
    binary, extension = sys.argv[1:]
    extension = str(Path(extension).resolve()).replace("'", "''")
    for threads in (1, 4):
        for _ in range(3):
            check(binary, extension, threads, lambda server, port: server.send_signal(signal.SIGTERM))
        # The other way out of a blocking serve: a request stops the servers.
        check(binary, extension, threads, lambda server, port: request(port, "POST", "/stop"))
    print("Stop under load: running requests finished and the process ended cleanly after SIGTERM and quackapi_stop")


if __name__ == "__main__":
    main()
