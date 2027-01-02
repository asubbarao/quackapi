"""Check over real sockets what quackapi_request cannot show: cached answers under concurrent writes, static files with
ranges, JSON arrays sent while the query runs, compressed streams, pages, and what happens when a server stops.

Usage: python test/python/test_cache_files_pages.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import gzip
import http.client
import json
import os
import random
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

PORT = 29374
ROWS = 2_000_000
KEY = {"X-API-Key": "alice-key"}


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def get(path, headers=None, method="GET"):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.request(method, path, headers=headers or {})
    return connection.getresponse()


def resident_mib(pid):
    return int(re.search(r"VmRSS:\s+(\d+)", Path(f"/proc/{pid}/status").read_text())[1]) / 1024


def setup(extension, folder):
    return f"""
LOAD '{extension}';
SET threads = 2;
CREATE TABLE counter AS SELECT 0 AS n;
CREATE TABLE runs(at TIMESTAMP);
CREATE AUTH keys AS API_KEY;
FROM quackapi_add_api_key('keys', 'alice-key', 'alice');
CREATE ROUTE counter GET '/counter' CACHE AS SELECT n FROM counter;
CREATE ROUTE bump POST '/bump' AS UPDATE counter SET n = n + 1 RETURNING n;
CREATE ROUTE slow GET '/slow' CACHE TTL '1h' AS SELECT count(*) AS n, now()::VARCHAR AS at, $k AS k FROM range(3000000000);
CREATE ROUTE brief GET '/brief' CACHE TTL '1s' AS SELECT sum(sin(a.range * b.range)) AS n FROM range(100000) a, range(3000) b;
CREATE ROUTE sleepy GET '/sleepy' AS SELECT count(*) AS n FROM range(200000000000);
CREATE ROUTE big GET '/big' WITH (stream := true) AS SELECT i, 'name ' || i AS name FROM range($n::BIGINT) t(i);
CREATE ROUTE page GET '/page' WITH (stream := true) AS SELECT '<p>' || i || '</p>' AS html FROM range(3) t(i);
CREATE ROUTE paged GET '/paged' PAGINATE BY id LIMIT 7 AS SELECT i AS id FROM range(50) t(i) WHERE i % 2 = $odd::INTEGER;
CREATE STATIC files '/files' FROM '{folder}';
CREATE STATIC nested '/files/nested' FROM '{folder}' REQUIRE keys;
CREATE ROUTE clear POST '/clear' AS SELECT cleared FROM quackapi_clear_cache();
CREATE GROUP closed WITH (prefix = '/closed');
CREATE MIDDLEWARE refuse AFTER GROUP closed AS SELECT false AS allow, 403 AS status, '{{"detail":"no"}}' AS body;
CREATE STATIC closed '/f' FROM '{folder}' GROUP closed;
CREATE STATIC private '/private' FROM '{folder}' REQUIRE keys;
CREATE HOOK up ON START AS COPY (SELECT 'up' AS x) TO '{folder}/up.csv';
CREATE HOOK down ON STOP AS COPY (SELECT 'down' AS x) TO '{folder}/down.csv';
SELECT * FROM quackapi_serve({PORT}, block := true, drain_timeout_sec := 1);
"""


def check_cache():
    # A write is followed at once by an answer that knows about it, however many requests are under way.
    stop = threading.Event()
    problems = []

    def read():
        last = 0
        while not stop.is_set():
            value = json.loads(get("/counter").read())[0]["n"]
            if value < last:
                problems.append(f"went back from {last} to {value}")
            last = value

    readers = [threading.Thread(target=read) for _ in range(6)]
    for reader in readers:
        reader.start()
    hits = 0
    for _ in range(300):
        connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
        connection.request("POST", "/bump")
        written = json.loads(connection.getresponse().read())[0]["n"]
        response = get("/counter")
        hits += response.getheader("X-Cache") == "HIT"
        seen = json.loads(response.read())[0]["n"]
        if seen < written:
            problems.append(f"wrote {written}, then read {seen}")
    stop.set()
    for reader in readers:
        reader.join()
    check(not problems, problems[:5])
    check(hits > 0, "nothing came from the cache")

    # Many requests for one missing answer run its query once.
    answers = []
    threads = [threading.Thread(target=lambda: answers.append(get("/slow?k=1").read())) for _ in range(8)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    check(len(answers) == 8 and len(set(answers)) == 1, answers)

    etag = get("/slow?k=1").getheader("ETag")
    response = get("/slow?k=1", {"If-None-Match": etag})
    check((response.status, response.read()) == (304, b""), response.status)

    # An answer that was under way when somebody cleared the cache is not kept.
    running = threading.Thread(target=lambda: get("/slow?k=2").read())
    running.start()
    time.sleep(0.2)
    check(running.is_alive(), "the query is too fast for this test")
    get("/clear", method="POST").read()
    running.join()
    check(get("/slow?k=2").getheader("X-Cache") == "MISS", "kept an answer from before the clear")

    # An answer that takes longer to make than it is kept is still kept, for that long after it was made.
    started = time.monotonic()
    get("/brief").read()
    check(time.monotonic() - started > 1, "the query is too fast for this test")
    check(get("/brief").getheader("X-Cache") == "HIT", "the time to keep an answer ran while the answer was made")


def check_files(folder):
    data = random.Random(1).randbytes(5_000_000)
    Path(folder, "large.bin").write_bytes(data * 8)
    Path(folder, "data.bin").write_bytes(data)
    Path(folder, "text.txt").write_text("quack " * 1000)
    outside = Path(folder).parent / (Path(folder).name + "-outside.txt")
    outside.write_text("secret")
    try:
        os.symlink(outside, Path(folder, "link.txt"))
        os.symlink("/etc", Path(folder, "etc"))
        os.mkfifo(Path(folder, "pipe"))
        for path in ("link.txt", "etc/passwd", "pipe", "../" + outside.name, "%2e%2e/" + outside.name):
            check(get("/files/" + path).status == 404, path)
    finally:
        outside.unlink()

    response = get("/files/data.bin")
    check(response.read() == data and response.getheader("Accept-Ranges") == "bytes", "whole file")
    etag = response.getheader("ETag")
    check(not etag.startswith("W/"), etag)
    for text, wanted in (("bytes=0-9", data[:10]), ("bytes=4999990-", data[-10:]), ("bytes=-5", data[-5:])):
        response = get("/files/data.bin", {"Range": text})
        check((response.status, response.read()) == (206, wanted), text)
    response = get("/files/data.bin", {"Range": "bytes=10-19"})
    check(response.getheader("Content-Range") == "bytes 10-19/5000000", response.getheaders())
    response.read()
    response = get("/files/data.bin", {"Range": "bytes=0-9", "If-Range": etag})
    check((response.status, response.read()) == (206, data[:10]), "If-Range that matches")
    response = get("/files/data.bin", {"Range": "bytes=0-9", "If-Range": '"old"'})
    check((response.status, response.read()) == (200, data), "If-Range of another version")
    check(get("/files/data.bin", {"Range": "bytes=9000000-"}).status == 416, "range outside the file")
    response = get("/files/data.bin", {"Range": "bytes=9000000-", "X-Request-ID": "r1"})
    check(response.getheader("Content-Range") == "bytes */5000000", response.getheaders())
    check(b"Range not satisfiable" in response.read() and not response.getheader("ETag"), "it says why")
    check(get("/files/data.bin", {"Range": "bytes=5-2"}).status == 200, "a range that makes no sense is ignored")
    response = get("/files/data.bin", {"Range": "items=0-9"})
    check((response.status, response.read()) == (200, data), "an unknown range unit")

    # Only files have ranges. A route sends its whole answer, also after a write.
    for text in ("bytes=100-", "bytes=0-1", "items=0-9", "nonsense"):
        response = get("/bump", {"Range": text, "Content-Length": "0"}, "POST")
        check(response.status == 200 and response.read().startswith(b'[{"n":'), (text, response.status))
    check(get("/counter", method="HEAD").getheader("Accept-Ranges") is None, "HEAD offers ranges")

    # An Accept header that cannot be read in full is no reason to refuse the request.
    for text in (
        "application/json,",
        ",application/json",
        "application/json,,text/csv",
        "application/json;q=abc",
        "json",
    ):
        response = get("/counter", {"Accept": text})
        check(response.status == 200 and response.read().startswith(b'[{"n":'), (text, response.status))
    response = get("/files/data.bin", {"If-None-Match": etag})
    check((response.status, response.read()) == (304, b""), "304")
    response = get("/files/data.bin", method="HEAD")
    check((response.getheader("Content-Length"), response.read()) == ("5000000", b""), response.getheaders())
    check(get("/private/data.bin", {"Range": "bytes=0-9"}).status == 401, "a range needs the sign-in too")
    check(get("/private/data.bin", {"Range": "bytes=0-9", **KEY}).read() == data[:10], "signed in")

    check(get("/files/nested/data.bin").status == 401, "a folder inside a public one")
    for path in (
        "/files//nested/data.bin",
        "//files/nested/data.bin",
        "/files/nested//data.bin",
        "/files/%2Fnested/data.bin",
    ):
        check(get(path).status in (401, 404), path)
    response = get("/closed/f/data.bin")
    check((response.status, response.read()) == (403, b'{"detail":"no"}'), "refused after a large file was found")

    response = get("/files/text.txt", {"Range": "bytes=-9000000"})
    check((response.status, response.read()) == (206, b"quack " * 1000), "a longer range from the end")

    # Text is compressed, a range of it is not.
    response = get("/files/text.txt", {"Accept-Encoding": "gzip"})
    check(response.getheader("Content-Encoding") == "gzip", response.getheaders())
    check(gzip.decompress(response.read()) == b"quack " * 1000, "gzip")
    response = get("/files/text.txt", {"Accept-Encoding": "gzip", "Range": "bytes=0-4"})
    check((response.status, response.read()) == (206, b"quack"), "range of a text")

    # A new version is served at once.
    time.sleep(0.01)
    Path(folder, "text.txt").write_text("new")
    check(get("/files/text.txt").read() == b"new", "changed file")


def check_streams(pid):
    before = resident_mib(pid) if sys.platform == "linux" else None
    response = get(f"/big?n={ROWS}")
    check(response.getheader("Content-Type") == "application/json", response.getheaders())
    check(response.getheader("Transfer-Encoding") == "chunked", response.getheaders())
    text = response.read()
    if before:
        grown = resident_mib(pid) - before
        check(grown < 64, f"{len(text) / 2**20:.0f} MiB answer grew the server by {grown:.0f} MiB")
    rows = json.loads(text)
    check(len(rows) == ROWS and rows[-1] == {"i": ROWS - 1, "name": f"name {ROWS - 1}"}, rows[-1])
    check(get("/big?n=0").read() == b"[]", "no rows")
    check(get("/big?n=1").read() == b'[{"i":0,"name":"name 0"}]', "one row")

    response = get("/page")
    check(response.getheader("Content-Type") == "text/html; charset=utf-8", response.getheaders())
    check(response.read() == b"<p>0</p><p>1</p><p>2</p>", "page")

    response = get("/big?n=300000", {"Accept-Encoding": "gzip"})
    check(response.getheader("Content-Encoding") == "gzip", response.getheaders())
    body = response.read()
    check(len(json.loads(gzip.decompress(body))) == 300000, "gzip stream")
    # The first rows can be read before the rest has come.
    response = get("/big?n=20000000", {"Accept-Encoding": "gzip"})
    first = zlib.decompressobj(31).decompress(response.read(20000))
    check(first.startswith(b'[{"i":0,'), first[:50])
    response.close()
    response = get("/big?n=300000", {"Accept-Encoding": "zstd"})
    check(response.getheader("Content-Encoding") == "zstd", response.getheaders())
    body = response.read()
    try:
        plain = subprocess.run(["zstd", "-dc"], input=body, stdout=subprocess.PIPE, check=True).stdout
        check(len(json.loads(plain)) == 300000, "zstd stream")
    except FileNotFoundError:
        print("no zstd program, so the zstd stream was not decoded")


def check_pages():
    ids, query = [], "?odd=1"
    for _ in range(10):
        response = get("/paged" + query)
        ids += [row["id"] for row in json.loads(response.read())]
        link = response.getheader("Link")
        if not link:
            break
        query = re.fullmatch(r'<(\?[^>]*)>; rel="next"', link)[1]
    check(ids == list(range(1, 50, 2)), ids)


def main():
    binary, extension = sys.argv[1:3]
    with tempfile.TemporaryDirectory() as folder:
        server = subprocess.Popen(
            [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        try:
            server.stdin.write(setup(extension, folder))
            server.stdin.flush()
            for _ in range(300):
                try:
                    get("/health").read()
                    break
                except ConnectionError:
                    time.sleep(0.1)
            check(Path(folder, "up.csv").exists(), "the start hook runs before the first request")
            check_cache()
            check_files(folder)
            check_streams(server.pid)
            check_pages()

            # A stop waits for running requests, but not longer than drain_timeout_sec, and then runs the hooks.
            answer = []
            waiting = threading.Thread(target=lambda: answer.append(get("/sleepy").status))
            waiting.start()
            time.sleep(0.5)
            download, stream = get("/files/large.bin"), get("/big?n=1000000")
            head = download.read(1000), stream.read(1000)
            started = time.monotonic()
            server.send_signal(signal.SIGTERM)
            time.sleep(0.2)
            size = len(head[0]) + len(download.read())
            check(size == 40_000_000, f"a download is finished before the server stops, not {size} bytes")
            check(len(json.loads(head[1] + stream.read())) == 1000000, "and so is a streamed answer")
            waiting.join()
            waited = time.monotonic() - started
            check(answer == [503] and 0.5 < waited < 10, (answer, waited))
            for _ in range(100):
                if Path(folder, "down.csv").exists():
                    break
                time.sleep(0.1)
            check(Path(folder, "down.csv").exists(), "the stop hook runs")
        finally:
            server.kill()
            server.wait()
    print("Cache, files, streams, pages and stopping: ok")


if __name__ == "__main__":
    main()
