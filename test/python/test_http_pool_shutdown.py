"""A process that still holds idle https connections ends cleanly, also after the databases that opened them are closed.

Usage: python test/python/test_http_pool_shutdown.py QUACKAPI_EXTENSION

Needs the duckdb package of the extension's version, its httpfs, and openssl. The pool belongs to the process, not to a
database, so this needs several databases in one process, which the DuckDB shell cannot give.
"""

import http.server
import os
import ssl
import subprocess
import sys
import tempfile
import threading
from pathlib import Path


class Echo(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def run_requests(extension, certificate, port):
    import duckdb

    config = {"allow_unsigned_extensions": "true"}
    if os.environ.get("DUCKDB_EXTENSION_DIRECTORY"):
        config["extension_directory"] = os.environ["DUCKDB_EXTENSION_DIRECTORY"]
    for cycle in range(20):
        connection = duckdb.connect(config=config)
        connection.execute("LOAD httpfs")
        connection.execute(f"LOAD '{extension}'")
        connection.execute(f"SET GLOBAL ca_cert_file = '{certificate}'")
        answer = connection.execute(
            f"SELECT status, error, body FROM quackapi_post('https://127.0.0.1:{port}/', '{cycle}')"
        ).fetchone()
        assert answer == (200, None, str(cycle)), answer
        idle = connection.execute("SELECT sum(idle) FROM quackapi_http_pool()").fetchone()[0]
        assert idle, "no connection is kept, so there is nothing for the end of the process to trip over"
        connection.close()


def main():
    extension = str(Path(sys.argv[1]).resolve())
    if len(sys.argv) == 4:
        run_requests(extension, *sys.argv[2:])
        return
    with tempfile.TemporaryDirectory() as folder:
        certificate, key = folder + "/cert.pem", folder + "/key.pem"
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=localhost"]
            + ["-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", certificate],
            check=True,
            capture_output=True,
        )
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(certificate, key)
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Echo)
        server.socket = context.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        child = subprocess.run(
            [sys.executable, __file__, extension, certificate, str(server.server_port)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        assert child.returncode == 0, f"the process ended with {child.returncode}\n{child.stdout}\n{child.stderr}"
    print("20 databases with kept https connections closed, and the process ended cleanly")


if __name__ == "__main__":
    main()
