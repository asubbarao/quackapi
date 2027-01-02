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


def files(*parts):
    """A multipart body of files only: (field name, file name, content) for each."""
    body = b""
    for name, filename, content in parts:
        body += (
            f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="{name}"; filename="{filename}"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n"
        ).encode()
        body += content + b"\r\n"
    return body + f"--{BOUNDARY}--\r\n".encode()


def upload(port, body, chunked=False, piece=65536, path="/upload", content_type=None):
    with socket.create_connection(("127.0.0.1", port), timeout=15) as client:
        client.settimeout(30)
        headers = [
            f"POST {path} HTTP/1.1".encode(),
            b"Host: localhost",
            b"Content-Type: " + (content_type or f"multipart/form-data; boundary={BOUNDARY}".encode()),
            b"Connection: close",
            b"Transfer-Encoding: chunked" if chunked else f"Content-Length: {len(body)}".encode(),
        ]
        client.sendall(b"\r\n".join(headers) + b"\r\n\r\n")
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
    port = 29369
    sql = f"""
LOAD '{extension}';
CREATE ROUTE upload POST '/upload' STATUS 201 ENVELOPE object AS
SELECT $file_filename::VARCHAR AS filename, strlen($file::VARCHAR) AS bytes, md5($file::VARCHAR) AS digest,
       $note::VARCHAR AS note;
CREATE ROUTE bytes POST '/bytes' AS SELECT octet_length($file::BLOB) AS bytes, md5($file::BLOB) AS digest;
CREATE ROUTE named_sql POST '/named-sql' AS SELECT $sql::VARCHAR AS sql, $sql_filename::VARCHAR AS name;
CREATE ROUTE pair POST '/pair' AS SELECT $x::VARCHAR AS x, $x_filename::VARCHAR AS x_filename;
CREATE ROUTE whole POST '/whole' PARAM f FILE AS SELECT $f.content_type AS type, $f.size AS size;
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
                "numbers-and-spaces.txt": b"1 2 3 45 678 " * 70000,
                "starts-like-a-number.txt": b"1.5 " + b"apples and pears " * 60000,
                "empty.txt": b"",
                "one-byte.txt": b"x",
                "one-number.txt": b"1.5",
                "padded-number.txt": b" 12 ",
                "exponent.txt": b"1e3\n",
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
            # The file's bytes are read where they arrived, so check each way a field can be named or typed.
            big = b"row of the big file\n" * 50000
            not_text = b"\xff\xfe" + big
            cases = [
                ("/bytes", files(("file", "raw.bin", not_text)), 200,
                 [{"bytes": len(not_text), "digest": hashlib.md5(not_text).hexdigest()}]),
                ("/named-sql", files(("sql", "query.txt", b"SELECT 1")), 200, [{"sql": "SELECT 1", "name": "query.txt"}]),
                # A file's name wins over another file whose field is called <field>_filename, in either order.
                ("/pair", files(("x", "first.txt", b"one"), ("x_filename", "second.txt", b"two")), 200,
                 [{"x": "one", "x_filename": "first.txt"}]),
                ("/pair", files(("x_filename", "second.txt", b"two"), ("x", "first.txt", b"one")), 200,
                 [{"x": "one", "x_filename": "first.txt"}]),
                ("/pair", files(("x", "first.txt", big)), 200, [{"x": big.decode(), "x_filename": "first.txt"}]),
            ]  # fmt: skip
            for path, body, expected_code, expected in cases:
                code, payload = upload(port, body, path=path)
                assert code == expected_code, (path, code, payload[:200])
                assert json.loads(payload) == expected, (path, payload[:200])
            code, payload = upload(port, multipart(not_text, "raw.bin", "beside the file"))
            assert code == 422 and json.loads(payload)["detail"][0]["msg"] == (
                "Input should be a valid string, unable to parse raw data as a unicode string"
            ), (
                code,
                payload[:200],
            )
            # Catches a 500 for a body that is the file itself when its Content-Type is not text after the media type:
            # the whole header is the file's type, and only the part before the ";" was checked (found by the fuzzer).
            for sent, kept in (
                (b"text/plain; charset=utf-8", "text/plain; charset=utf-8"),
                (b"text/plain; x=\x94\x94", None),
            ):
                code, payload = upload(port, b"hi", path="/whole", content_type=sent)
                assert (code, json.loads(payload)) == (200, [{"type": kept, "size": 2}]), (sent, code, payload[:200])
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
