"""Uploads arrive whole: every byte of a file, its name, and the fields sent beside it.

Usage: python test/python/test_upload.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import hashlib
import json
import socket
import subprocess
import sys
import time
from pathlib import Path

BOUNDARY = "----quackapi-upload-test"


def wait_for_server(process, port):
    deadline = time.monotonic() + 20
    while True:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            if process.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError("Server did not become ready")
            time.sleep(0.05)


def multipart(content, filename, note):
    return (
        (
            f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="note"\r\n\r\n{note}\r\n'
            f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="file"; filename="{filename}"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n"
        ).encode()
        + content
        + f"\r\n--{BOUNDARY}--\r\n".encode()
    )


def upload(port, body, chunked=False, piece=65536):
    with socket.create_connection(("127.0.0.1", port), timeout=15) as client:
        client.settimeout(30)
        headers = [
            "POST /upload HTTP/1.1",
            "Host: localhost",
            f"Content-Type: multipart/form-data; boundary={BOUNDARY}",
            "Connection: close",
            "Transfer-Encoding: chunked" if chunked else f"Content-Length: {len(body)}",
        ]
        client.sendall(("\r\n".join(headers) + "\r\n\r\n").encode())
        for offset in range(0, len(body), piece):
            part = body[offset : offset + piece]
            client.sendall(f"{len(part):x}\r\n".encode() + part + b"\r\n" if chunked else part)
        if chunked:
            client.sendall(b"0\r\n\r\n")
        response = b""
        while True:
            received = client.recv(65536)
            if not received:
                break
            response += received
    head, _, payload = response.partition(b"\r\n\r\n")
    return int(head.split()[1]), payload


def main():
    if len(sys.argv) != 3:
        raise SystemExit("Usage: test_upload.py DUCKDB_BINARY QUACKAPI_EXTENSION")
    binary, extension = sys.argv[1], Path(sys.argv[2]).resolve()
    port = 29371
    sql = f"""
LOAD '{extension}';
CREATE ROUTE upload POST '/upload' STATUS 201 ENVELOPE object AS
SELECT $file_filename::VARCHAR AS filename, strlen($file::VARCHAR) AS bytes, md5($file::VARCHAR) AS digest,
       $note::VARCHAR AS note;
SELECT * FROM quackapi_serve({port}, host := '127.0.0.1', access_log := false, block := true);
"""
    with subprocess.Popen(
        [binary, "-unsigned", "-c", sql], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE
    ) as server:
        try:
            wait_for_server(server, port)
            # Text that looks like a number at the start, at the end, or not at all: the file is text either way.
            contents = {
                "words.txt": b"lorem ipsum dolor sit amet " * 40000,
                "digits.txt": b"1234567890" * 100000,
                "starts-like-a-number.txt": b"1.5 " + b"apples and pears " * 60000,
                "empty.txt": b"",
                "one-byte.txt": b"x",
            }
            for filename, content in contents.items():
                for chunked in (False, True):
                    for piece in (65536, 1000):
                        code, payload = upload(port, multipart(content, filename, "beside the file"), chunked, piece)
                        assert code == 201, (filename, chunked, piece, code, payload[:200])
                        answer = json.loads(payload)
                        assert answer == {
                            "filename": filename,
                            "bytes": len(content),
                            "digest": hashlib.md5(content).hexdigest(),
                            "note": "beside the file",
                        }, (filename, chunked, piece, answer)
            print("Uploads: files up to 1 MB arrive whole, by length and chunked, in large and small pieces")
        finally:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()


if __name__ == "__main__":
    main()
