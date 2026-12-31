"""quackapi_serve looks for curl_httpfs when it starts. Without a way to the download servers that must not take long.

Usage: python test/python/test_start_offline.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from test_background_jobs import free_port


def proxy(answer):
    """Every download goes through it. Without an answer it stays silent, like a firewall that drops packets."""
    listener = socket.create_server(("127.0.0.1", 0), backlog=100)
    clients, asked = [], []

    def run():
        while True:
            client, _ = listener.accept()
            clients.append(client)
            if answer:
                asked.append(client.recv(65536).split(b"\r\n")[0].decode())
                client.sendall(f"HTTP/1.1 {answer}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".encode())
                client.close()

    threading.Thread(target=run, daemon=True).start()
    return listener.getsockname()[1], clients, asked


def seconds_to_start(binary, extension, answer):
    proxy_port, clients, asked = proxy(answer)
    port = free_port()
    with tempfile.TemporaryDirectory() as home:
        started = time.monotonic()
        server = subprocess.Popen(
            [binary, "-unsigned", "-no-agent", "-bail", "-c"]
            + [
                f"SET http_proxy = 'http://127.0.0.1:{proxy_port}'; SET extension_directory = '{home}';"
                f"LOAD '{extension}'; CREATE ROUTE one GET '/one' AS SELECT 1 AS n;"
                f"FROM quackapi_serve({port}, access_log := false, block := true);"
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            env={**os.environ, "HOME": home},
        )
        try:
            while True:
                assert server.poll() is None, server.stderr.read()
                assert time.monotonic() - started < 60, "the server did not start in 60 seconds"
                try:
                    client = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                    client.request("GET", "/one")
                    assert client.getresponse().status == 200
                    break
                except OSError:
                    time.sleep(0.05)
            took = time.monotonic() - started
        finally:
            server.send_signal(signal.SIGTERM)
            errors = server.communicate(timeout=20)[1]
        assert clients, "nothing was tried"
        # A server that answers is there, whatever it says to a question for its front page.
        tried = any("httpfs.duckdb_extension" in line for line in asked)
        assert tried == bool(answer and answer < "500"), asked
        assert "http_client=httplib reason=curl_httpfs_unavailable" in errors, errors
    return took


if __name__ == "__main__":
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    for answer, limit in ((None, 6), ("503 Service Unavailable", 2.5), ("403 Forbidden", 2.5)):
        took = seconds_to_start(binary, extension, answer)
        assert took < limit, f"{took:.1f} s to start with downloads answered by {answer}"
        print(f"downloads answered by {answer}: started in {took:.1f} s")
