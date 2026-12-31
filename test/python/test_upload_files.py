"""PARAM ... FILE and BODY CSV, NDJSON, PARQUET: bodies that go to disk, and are gone when the request ends.

Usage: python test/python/test_upload_files.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import hashlib
import json
import os
import random
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

KEY = "k3y-used-only-in-this-test"
BOUNDARY = "----quackapi-files"
MIB = 1024 * 1024
LINUX = sys.platform.startswith("linux")


class Server:
    def __init__(self, binary, extension, folder, sql, options="", settings=""):
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            self.port = reservation.getsockname()[1]
        self.temp = Path(folder) / "temp"
        script = f"""
SET temp_directory = '{self.temp}';
{settings}
LOAD '{extension}';
{sql}
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS ok;
CREATE ROUTE stop POST '/stop' AS SELECT * FROM quackapi_stop({self.port});
FROM quackapi_serve({self.port}, host := '127.0.0.1', access_log := false, http_client := 'httplib', block := true
  {options});
"""
        self.errors = tempfile.TemporaryFile()
        self.process = subprocess.Popen(
            [binary, "-unsigned", "-c", script], stdout=subprocess.DEVNULL, stderr=self.errors
        )
        deadline = time.monotonic() + 30
        while True:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                if self.process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("Server did not become ready: " + self.stderr())
                time.sleep(0.05)

    def stderr(self):
        self.errors.seek(0)
        return self.errors.read().decode(errors="replace")

    def files(self):
        """The uploads on disk, without the lock files."""
        return [path for path in self.temp.glob("quackapi-uploads-*/*") if path.name != "lock"]

    def wait_until_empty(self):
        deadline = time.monotonic() + 10
        while self.files():
            assert time.monotonic() < deadline, self.files()
            time.sleep(0.02)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()


def head(port, path, headers):
    client = socket.create_connection(("127.0.0.1", port), timeout=30)
    lines = [f"POST {path} HTTP/1.1", "Host: localhost", *(f"{name}: {value}" for name, value in headers.items())]
    client.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())
    return client


def answer(client):
    response = b""
    while True:
        try:
            piece = client.recv(65536)
        except ConnectionResetError:
            break
        if not piece:
            break
        response += piece
    client.close()
    first, _, payload = response.partition(b"\r\n\r\n")
    assert first, "no answer"
    return int(first.split()[1]), payload


def post(port, path, body, content_type=None, chunked=False, **more):
    headers = {"Connection": "close", **{name.replace("_", "-"): value for name, value in more.items()}}
    if content_type:
        headers["Content-Type"] = content_type
    headers.update({"Transfer-Encoding": "chunked"} if chunked else {"Content-Length": len(body)})
    client = head(port, path, headers)
    try:
        for offset in range(0, len(body), 65536):
            piece = body[offset : offset + 65536]
            client.sendall(f"{len(piece):x}\r\n".encode() + piece + b"\r\n" if chunked else piece)
        if chunked:
            client.sendall(b"0\r\n\r\n")
    except (BrokenPipeError, ConnectionResetError):
        pass  # Refused before the end.
    status, payload = answer(client)
    return status, json.loads(payload) if payload else None


def form(*parts):
    body = b""
    for name, filename, content in parts:
        file = f'; filename="{filename}"\r\nContent-Type: application/x-thing' if filename else ""
        body += f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="{name}"{file}\r\n\r\n'.encode()
        body += content + b"\r\n"
    return body + f"--{BOUNDARY}--\r\n".encode()


FORM = f"multipart/form-data; boundary={BOUNDARY}"


def plain_answers(server):
    client = socket.create_connection(("127.0.0.1", server.port), timeout=30)
    client.sendall(b"GET /plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
    status, payload = answer(client)
    assert (status, payload) == (200, b'[{"ok":1}]'), (status, payload, server.stderr())


def check_files(server, folder):
    port = server.port
    content = random.Random(1).randbytes(3 * MIB + 17)
    digest = hashlib.md5(content).hexdigest()
    for chunked in (False, True):
        status, rows = post(port, "/file", content, "video/mp4", chunked)
        assert status == 200 and rows[0]["digest"] == digest and rows[0]["size"] == len(content), rows
        assert rows[0]["content_type"] == "video/mp4" and rows[0]["filename"] is None, rows
        assert not Path(rows[0]["path"]).exists()
        status, rows = post(
            port, "/files", form(("note", "", b"hi"), ("f", "../a.mp4", content), ("f", "b", b"")), FORM, chunked
        )
        assert status == 200, rows
        assert [(row["filename"], row["size"], row["note"]) for row in rows] == [
            ("../a.mp4", len(content), "hi"),
            ("b", 0, "hi"),
        ]
        assert rows[0]["digest"] == digest and "a.mp4" not in rows[0]["path"], rows
    server.wait_until_empty()

    # Only this user can read them while they are there.
    waiting = threading.Thread(target=post, args=(port, "/slow", content, "video/mp4"))
    waiting.start()
    deadline = time.monotonic() + 10
    while not (server.files() and server.files()[0].stat().st_size == len(content)):
        assert time.monotonic() < deadline
        time.sleep(0.01)
    file = server.files()[0]
    if os.name != "nt":
        assert stat.S_IMODE(file.stat().st_mode) == 0o600 and stat.S_IMODE(file.parent.stat().st_mode) == 0o700
    waiting.join()
    server.wait_until_empty()

    # After an error, a timeout, and a client that leaves while it sends or while the handler runs.
    assert post(port, "/fails", content, "video/mp4")[0] == 500
    assert post(port, "/too-slow", content, "video/mp4")[0] == 504
    server.wait_until_empty()
    client = head(port, "/file", {"Content-Type": "video/mp4", "Content-Length": len(content)})
    client.sendall(content[: 2 * MIB])
    while not server.files():
        time.sleep(0.01)
    client.close()
    server.wait_until_empty()
    client = head(port, "/slow", {"Content-Type": "video/mp4", "Content-Length": len(content)})
    client.sendall(content)
    client.close()
    server.wait_until_empty()

    # The time that a client takes to send is not the handler's: TIMEOUT 1 holds for the handler alone.
    client = head(port, "/quick", {"Content-Type": "video/mp4", "Content-Length": 4 * 65536, "Connection": "close"})
    for _ in range(4):
        time.sleep(0.4)
        client.sendall(content[:65536])
    assert answer(client)[0] == 200

    # Kept, but only by a request that went well, and never over another file.
    keep = Path(folder) / "keep"
    status, rows = post(port, "/keep?name=a.bin", content, "video/mp4")
    assert status == 200 and rows == [{"path": str(keep / "a.bin")}], rows
    assert (keep / "a.bin").read_bytes() == content
    assert post(port, "/keep?name=a.bin", b"other", "video/mp4")[0] == 409
    assert (keep / "a.bin").read_bytes() == content
    for name in ("..", ".hidden", "..%2Fout", "a%5Cb", "a%00b", "", "x" * 256):
        assert post(port, f"/keep?name={name}", b"x", "video/mp4")[0] == 422, name
    assert post(port, "/keep-fails", content, "video/mp4")[0] == 500
    client = head(port, "/keep-stream", {"Content-Type": "video/mp4", "Content-Length": 8, "Connection": "close"})
    client.sendall(b"streamed")
    assert answer(client)[0] == 200
    deadline = time.monotonic() + 5
    while server.files() and time.monotonic() < deadline:
        time.sleep(0.02)
    assert sorted(path.name for path in keep.iterdir()) == ["a.bin", "stream.bin"]

    # Many at the same time.
    bodies = [os.urandom(random.Random(n).randrange(200000)) for n in range(100)]
    with ThreadPoolExecutor(100) as pool:
        answers = list(pool.map(lambda body: post(port, "/file", body, "video/mp4"), bodies))
    for body, (status, rows) in zip(bodies, answers):
        assert status == 200 and rows[0]["digest"] == hashlib.md5(body).hexdigest(), (status, rows)
    server.wait_until_empty()
    plain_answers(server)


def check_limits(server):
    port = server.port
    # A route with a limit of its own may go beyond the server's 1 MiB; one without may not.
    assert post(port, "/file", b"x" * (3 * MIB), "video/mp4")[0] == 200
    assert post(port, "/default", b"x" * MIB, "video/mp4")[0] == 200
    for chunked in (False, True):
        status, body = post(port, "/default", b"x" * (MIB + 1), "video/mp4", chunked)
        assert (status, body) == (413, {"detail": f"Request body too large: the limit is {MIB} bytes"}), body
        # The text of a form stays in memory, where the server's limit holds.
        assert post(port, "/files", form(("note", "", b"x" * (MIB + 1)), ("f", "a", b"")), FORM, chunked)[0] == 413
    assert post(port, "/files", form(*[("f", "a", b"")] * 1025), FORM)[0] == 413
    # Bytes that belong to no part are not kept until the end.
    began = time.monotonic()
    junk = b"x" * (64 * MIB)
    whole = form(("note", "", b"hi"), ("f", "a", b"1"))
    first = whole.index(b"\r\n")
    for body in (junk + b"\r\n" + whole, whole[:first] + junk + whole[first:]):
        assert post(port, "/files", body, FORM)[0] == 400
    assert time.monotonic() - began < 20
    assert post(port, "/files", b"A preamble.\r\n" + whole, FORM)[0] == 200
    client = head(port, "/file", {"Content-Type": "video/mp4", "Content-Length": 10**12, "Connection": "close"})
    assert answer(client)[0] == 413
    server.wait_until_empty()

    # Who may not send is told so before anything is received.
    client = head(
        port, "/guarded", {"Content-Type": "video/mp4", "Content-Length": 100 * MIB, "Expect": "100-continue"}
    )
    status, _ = answer(client)
    assert status == 401
    client = head(port, "/guarded", {"Content-Type": "video/mp4", "Content-Length": 100 * MIB, "X-Key": "wrong"})
    assert answer(client)[0] == 401
    assert not server.files()
    client = head(
        port,
        "/guarded",
        {
            "Content-Type": "video/mp4",
            "Content-Length": 5,
            "Expect": "100-continue",
            "X-Key": KEY,
            "Connection": "close",
        },
    )
    assert client.recv(100).startswith(b"HTTP/1.1 100 ")
    client.sendall(b"hello")
    assert answer(client)[0] == 200
    # The refused body is not taken for the next request on the connection.
    client = head(port, "/guarded", {"Content-Type": "video/mp4", "Content-Length": 60})
    client.sendall(b"GET /plain HTTP/1.1\r\nHost: localhost\r\n\r\n".ljust(60))
    client.sendall(b"GET /plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
    client.settimeout(10)
    response = b""
    while piece := client.recv(65536):
        response += piece
    assert response.count(b"HTTP/1.1 ") == 2 and response.count(b'[{"ok":1}]') == 1, response


def memory(server):
    text = Path(f"/proc/{server.process.pid}/status").read_text()
    return int(text.split("VmHWM:")[1].split()[0]) * 1024


def check_memory(server):
    size = 512 * MIB
    before = memory(server)
    client = head(server.port, "/size", {"Content-Type": "video/mp4", "Content-Length": size, "Connection": "close"})
    piece = bytes(MIB)
    for _ in range(size // MIB):
        client.sendall(piece)
    status, body = answer(client)
    assert status == 200 and json.loads(body) == [{"size": size}], body
    grown = memory(server) - before
    assert grown < 64 * MIB, f"{size} bytes grew the server by {grown}"


def check_idempotent(server):
    def send(body, filename="a"):
        return post(server.port, "/once", form(("f", filename, body)), FORM, X_Key=KEY, Idempotency_Key="1")

    first = send(b"one")
    assert first[0] == 200 and send(b"one") == first, first
    assert send(b"two")[0] == 422 and send(b"one", "b")[0] == 422
    server.wait_until_empty()


def check_rows(server, folder):
    port = server.port
    count = 50000
    data = "id,name\n" + "".join(f'{i},"n, {i}"\n' for i in range(count))
    lines = "".join(json.dumps({"id": i, "name": f"n, {i}"}) + "\n" for i in range(count))
    parquet = (Path(folder) / "rows.parquet").read_bytes()
    expected = [{"n": count, "ids": count * (count - 1) // 2, "last": f"n, {count - 1}"}]
    for media, body in (
        ("text/csv", data.encode()),
        ("application/x-ndjson", lines.encode()),
        ("application/vnd.apache.parquet", parquet),
    ):
        for chunked in (False, True):
            assert post(port, "/rows", body, media, chunked) == (200, expected), media
    broken = data.replace("40000,", "4oooo,", 1).encode()
    status, body = post(port, "/rows", broken, "text/csv")
    assert status == 422 and body["detail"][0]["loc"] == ["body", 40002, "id"], body
    broken = lines.replace('"id": 40000,', '"id": "4oooo",', 1).encode()
    status, body = post(port, "/rows", broken, "application/x-ndjson")
    assert status == 422 and body["detail"][0]["loc"] == ["body", 40001, "id"], body

    # A small file can stand for more values than its size lets one expect.
    status, body = post(port, "/rows", (Path(folder) / "many.parquet").read_bytes(), "application/vnd.apache.parquet")
    assert status == 422 and body["detail"][0]["type"] == "too_long", body

    # Damaged Parquet data is the client's mistake, and never the end of the server.
    small = (Path(folder) / "small.parquet").read_bytes()
    damage = random.Random(7)
    seen = set()
    for _ in range(300):
        body = bytearray(small)
        for _ in range(damage.choice((1, 1, 2, 5, 20))):
            body[damage.randrange(len(body))] = damage.randrange(256)
        if damage.random() < 0.1:
            del body[damage.randrange(len(body)) :]
        status, text = post(port, "/rows", bytes(body), "application/vnd.apache.parquet")
        assert status in (200, 422), (status, text)
        assert "quackapi-uploads" not in json.dumps(text), text
        seen.add(status)
    assert seen == {200, 422}

    # Every number of the footer, made negative. One such size used to stop the database.
    footer = len(small) - 8 - int.from_bytes(small[-8:-4], "little")
    for position in range(footer, len(small) - 8):
        body = bytearray(small)
        body[position] ^= 1
        status, text = post(port, "/lists", bytes(body), "application/vnd.apache.parquet")
        assert status in (200, 422), (position, status, text)
        assert "quackapi-uploads" not in json.dumps(text), text

    # The row of a value that does not fit, also inside a STRUCT.
    status, body = post(port, "/dates", (Path(folder) / "dates.parquet").read_bytes(), "application/vnd.apache.parquet")
    assert status == 422 and body["detail"][0]["loc"] == ["body", 3, "s"], body

    # The values of one list count too.
    lists = (Path(folder) / "lists.parquet").read_bytes()
    assert len(lists) < 10 * MIB, len(lists)
    status, body = post(port, "/lists", lists, "application/vnd.apache.parquet")
    assert status == 422 and body["detail"][0]["type"] == "too_long", body

    # DuckDB crashes, though not every time, when it converts such lines by itself.
    line = '1,"{\'a\': 1, \'b\': q}","{""a"":1}"\n'.encode()
    for bad in (b'1,"{\'a\': \xff, \'b\': q}",1\n', b'1,"{\'a\': x, \'b\': q}",1\n', b"1,1,\xff\n", b"x,1\n"):
        for lead in (0, 3, 3000) * 5:
            status, body = post(port, "/nested", b"id,s,j\n" + line * lead + bad + line * 5, "text/csv")
            assert status == 422 and body["detail"][0]["loc"][:2] == ["body", lead + 2], (bad, lead, status, body)

    # An empty line is no row, but it is a line.
    odd = b'id,name\n\n1,"a\n""\n\nb"\n2,ab\n\nx,1\n3\ny,2'
    status, body = post(port, "/rows", odd, "text/csv")
    assert status == 422 and [issue["loc"] for issue in body["detail"]] == [
        ["body", 6, "id"],
        ["body", 7],
        ["body", 8, "id"],
    ], body

    # DuckDB sets memory aside for each column.
    began = time.monotonic()
    names = "id,name," + ",".join(f"c{i}" for i in range(100000))
    status, body = post(port, "/rows", names.encode() + b"\n", "text/csv")
    assert status == 422 and body["detail"][0]["type"] == "too_long", body
    assert time.monotonic() - began < 5
    plain_answers(server)
    server.wait_until_empty()


ROUTES = """
CREATE ROUTE file POST '/file' PARAM f FILE WITH (max_request_bytes := 1073741824) AS
SELECT $f.filename AS filename, $f.content_type AS content_type, $f.size AS size, $f.path AS path, md5(content) AS digest
FROM read_blob($f.path);
CREATE ROUTE size POST '/size' PARAM f FILE WITH (max_request_bytes := 1073741824) AS SELECT $f.size AS size;
CREATE ROUTE files POST '/files' PARAM f FILE[] PARAM note WITH (max_request_bytes := 1073741824) AS
SELECT f.filename, f.size, f.path, $note AS note, md5(b.content) AS digest
FROM unnest($f) WITH ORDINALITY t(f, position)
JOIN read_blob(to_json($f) ->> '$[*].path') b ON parse_filename(b.filename) = parse_filename(f.path) ORDER BY position;
CREATE ROUTE default_limit POST '/default' PARAM f FILE AS SELECT $f.size AS size;
CREATE ROUTE slow POST '/slow' PARAM f FILE WITH (max_request_bytes := 1073741824) AS SELECT count(*) AS n, $f.size AS s FROM range(300000000) t(i) WHERE hash(i) % 7 = 1;
CREATE ROUTE too_slow POST '/too-slow' PARAM f FILE TIMEOUT 1 WITH (max_request_bytes := 1073741824) AS
SELECT count(*) AS n, $f.size AS s FROM range(100000000000) t(i) WHERE hash(i) % 7 = 1;
CREATE ROUTE quick POST '/quick' PARAM f FILE TIMEOUT 1 WITH (max_request_bytes := 1073741824) AS SELECT $f.size AS size;
CREATE ROUTE fails POST '/fails' PARAM f FILE WITH (max_request_bytes := 1073741824) AS SELECT error('no') AS x, $f.size AS s;
CREATE AUTH key AS API_KEY ( HEADER 'X-Key' );
FROM quackapi_add_api_key('key', 'k3y-used-only-in-this-test', 'tester');
CREATE ROUTE guarded POST '/guarded' REQUIRE key PARAM f FILE WITH (max_request_bytes := 1073741824) AS SELECT $f.size AS size;
CREATE ROUTE once POST '/once' REQUIRE key IDEMPOTENT PARAM f FILE AS SELECT $f.path AS path, uuid() AS id;
"""


def main():
    if len(sys.argv) != 3:
        raise SystemExit("Usage: test_upload_files.py DUCKDB_BINARY QUACKAPI_EXTENSION")
    binary, extension = sys.argv[1], Path(sys.argv[2]).resolve()
    with tempfile.TemporaryDirectory() as folder:
        folder = os.path.realpath(folder)
        (Path(folder) / "keep").mkdir()
        keep = f"""
CREATE ROUTE keep POST '/keep' PARAM f FILE WITH (max_request_bytes := 1073741824) AS
SELECT quackapi_keep_file($f.path, '{folder}/keep', $name) AS path;
CREATE ROUTE keep_fails POST '/keep-fails' PARAM f FILE WITH (max_request_bytes := 1073741824) AS
SELECT error(quackapi_keep_file($f.path, '{folder}/keep', 'fails.bin')) AS path;
CREATE ROUTE keep_stream POST '/keep-stream' PARAM f FILE WITH (stream := true) AS
SELECT quackapi_keep_file($f.path, '{folder}/keep', 'stream.bin') AS path;
COPY (SELECT i AS id, 'n, ' || i AS name FROM range(50000) t(i)) TO '{folder}/rows.parquet';
COPY (SELECT i AS id, CASE WHEN i % 3 = 0 THEN NULL ELSE 'n' || i % 5 END AS name, [i, 2] AS other FROM range(300) t(i))
  TO '{folder}/small.parquet' (COMPRESSION snappy);
COPY (SELECT 1 AS id, 'n' AS name FROM range(20000000)) TO '{folder}/many.parquet';
CREATE ROUTE rows POST '/rows' BODY CSV, NDJSON, PARQUET (id INTEGER, name VARCHAR) WITH (max_request_bytes := 10485760) AS
SELECT count(*) AS n, sum(id)::BIGINT AS ids, max_by(name, id) AS last FROM quackapi_body();
COPY (SELECT [1 FOR x IN range(11000000)] AS other) TO '{folder}/lists.parquet';
COPY (SELECT {{'d': CASE i WHEN 2 THEN 'no' ELSE '2026-01-01' END}} AS s FROM range(5) t(i)) TO '{folder}/dates.parquet';
CREATE ROUTE dates POST '/dates' BODY PARQUET (s STRUCT(d DATE)) AS SELECT s FROM quackapi_body();
CREATE ROUTE lists POST '/lists' BODY PARQUET (other BIGINT[]) WITH (max_request_bytes := 10485760) AS
SELECT sum(len(other)) AS n FROM quackapi_body();
CREATE ROUTE nested POST '/nested' BODY CSV (id INTEGER, s STRUCT(a INTEGER, b VARCHAR), j JSON) AS
SELECT * FROM quackapi_body();
"""
        with Server(binary, extension, folder, ROUTES + keep, options=f", max_request_bytes := {MIB}") as server:
            check_files(server, folder)
            check_limits(server)
            check_idempotent(server)
            check_rows(server, folder)
            if LINUX:
                check_memory(server)
            server.wait_until_empty()

            # Another server of this user starts on the same folder, and leaves the files of this one alone.
            client = head(
                server.port, "/file", {"Content-Type": "video/mp4", "Content-Length": 100, "Connection": "close"}
            )
            client.sendall(b"x" * 50)
            while not server.files():
                time.sleep(0.01)
            with Server(binary, extension, folder, ROUTES) as other:
                assert post(other.port, "/size", b"abc", "video/mp4") == (200, [{"size": 3}])
                assert len(server.files()) == 1
                client.sendall(b"x" * 50)
                assert answer(client)[0] == 200

                # What a killed process leaves is deleted at the next start.
                client = head(server.port, "/file", {"Content-Type": "video/mp4", "Content-Length": 100})
                client.sendall(b"x" * 50)
                while not server.files():
                    time.sleep(0.01)
                if os.name != "nt":
                    server.process.send_signal(signal.SIGKILL)
                    server.process.wait()
                    assert server.files()
                    with Server(binary, extension, folder, ROUTES, options=", read_timeout_sec := 8") as third:
                        assert not third.files()
                        folders = list(third.temp.glob("quackapi-uploads-*"))
                        assert len(folders) == 1, folders

                        # A stop in the middle of an upload.
                        client = head(third.port, "/file", {"Content-Type": "video/mp4", "Content-Length": 100})
                        client.sendall(b"x" * 50)
                        while not third.files():
                            time.sleep(0.01)
                        # The server waits for the client for its read_timeout_sec, once.
                        post(third.port, "/stop", b"")
                        third.process.wait(timeout=15)
                        assert not third.files()
                        assert len(list(third.temp.glob("quackapi-uploads-*"))) == 1
                client.close()

        # SQL may open files in DuckDB's temp_directory and nowhere else, which is enough.
        locked = """
CREATE ROUTE rows POST '/rows' BODY CSV (id INTEGER) AS SELECT sum(id) AS s FROM quackapi_body();
SET enable_external_access = false;
"""
        with Server(binary, extension, folder, ROUTES + locked) as server:
            assert post(server.port, "/file", b"abc", "text/plain")[1][0]["digest"] == hashlib.md5(b"abc").hexdigest()
            assert post(server.port, "/rows", b"id\n1\n2\n", "text/csv") == (200, [{"s": 3}])
    print("Uploads on disk passed")


if __name__ == "__main__":
    main()
