"""quackapi_serve reports a port that another server holds, and shares one only when asked to.

Usage: python test/python/test_port_in_use.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import socket
import subprocess
import sys
import time
import urllib.request
from contextlib import contextmanager
from pathlib import Path


def serve_sql(extension, name, port, options=""):
    return f"""
LOAD '{extension}';
CREATE ROUTE who GET '/who' AS SELECT '{name}' AS text;
SELECT * FROM quackapi_serve({port}, access_log := false, http_client := 'httplib' {options});
"""


def get(host, port):
    # No proxy: the servers are on this machine.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(f"http://{host}:{port}/who", timeout=5) as response:
        return response.read().decode()


@contextmanager
def server(binary, extension, name, port, options=""):
    sql = serve_sql(extension, name, port, options + ", block := true")
    process = subprocess.Popen(
        [binary, "-unsigned", "-c", sql], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True
    )
    try:
        yield process
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def wait_until_serving(host, port):
    deadline = time.monotonic() + 20
    while True:
        try:
            return get(host, port)
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)


def run(binary, sql):
    return subprocess.run([binary, "-unsigned", "-bail", "-c", sql], capture_output=True, text=True, timeout=60)


def main():
    binary, extension = sys.argv[1:]
    extension = str(Path(extension).resolve()).replace("'", "''")
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]

    for host in ("127.0.0.1", "localhost"):
        option = f", host := '{host}'"
        with server(binary, extension, "first", port, option):
            assert wait_until_serving(host, port) == "first"
            second = run(binary, serve_sql(extension, "second", port, option))
            assert second.returncode != 0, second.stdout
            assert f"failed to bind to {host}:{port}" in second.stderr, second.stderr
            assert {get(host, port) for _ in range(20)} == {"first"}

    # A stopped server gives its port back at once, also to the process that held it.
    restart = f"FROM quackapi_stop({port}); FROM quackapi_serve({port}, access_log := false, http_client := 'httplib');"
    again = run(binary, serve_sql(extension, "again", port) + restart * 20)
    assert again.returncode == 0, again.stderr

    if hasattr(socket, "SO_REUSEPORT"):
        shared = ", reuse_port := true"
        with server(binary, extension, "first", port, shared):
            assert wait_until_serving("127.0.0.1", port) == "first"
            second = run(binary, serve_sql(extension, "second", port, shared))
            assert second.returncode == 0, second.stderr
            alone = run(binary, serve_sql(extension, "third", port))
            assert alone.returncode != 0, alone.stdout
    print("Port in use: reported on 127.0.0.1 and localhost, freed by a stop, shared only with reuse_port")


if __name__ == "__main__":
    main()
