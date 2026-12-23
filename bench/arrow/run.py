"""Time JSON and Arrow, answers and inserts, in Quackapi and in FastAPI with the same data and routes.

Usage: uv run --with fastapi --with 'uvicorn[standard]' --with pyarrow --with duckdb==2.0.0 \
       python bench/arrow/run.py DUCKDB_BINARY QUACKAPI_EXTENSION RESULTS.csv [REPEATS]

One request at a time. Both servers get the same two processor cores and the client gets the others. Every repeat
goes through all cases on both servers, in a new random order, so that a slow moment hits all alike. Two times are
kept: until the last byte, and until the client has a pyarrow table.
"""

import csv
import datetime
import http.client
import io
import json
import os
import random
import statistics
import subprocess
import sys
import time
from pathlib import Path

import pyarrow as pa
import pyarrow.compute

HERE = Path(__file__).parent
PORTS = {"quackapi": 29475, "fastapi": 29476}
SIZES = [100, 10_000, 200_000]
STREAM = "application/vnd.apache.arrow.stream"


def trades(n):
    start = datetime.datetime(2026, 1, 1)
    return [
        {
            "id": i,
            "name": f"name {i % 5000}",
            "price": (i % 9973) / 100,
            "sold_at": (start + datetime.timedelta(seconds=i)).isoformat(),
        }
        for i in range(n)
    ]


def to_table(rows):
    table = pa.Table.from_pylist(rows)
    at = pa.compute.strptime(table["sold_at"], "%Y-%m-%dT%H:%M:%S", "us")
    return table.set_column(3, "sold_at", at)


def bodies(n):
    rows = trades(n)
    sink = io.BytesIO()
    table = to_table(rows)
    with pa.ipc.new_stream(sink, table.schema) as writer:
        writer.write_table(table)
    return {"/insert-json": json.dumps(rows).encode(), "/insert-arrow": sink.getvalue()}


def decode(path, data):
    if path == "/json":
        return pa.Table.from_pylist(json.loads(data))
    return pa.ipc.open_stream(data).read_all()


def start(binary, extension, cores):
    pin = ["taskset", "-c", cores]
    quackapi = subprocess.Popen(
        [*pin, binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        text=True,
    )
    load = "" if extension == "-" else f"LOAD '{extension}';"
    sql = (HERE / "seed.sql").read_text() + (HERE / "quackapi.sql").read_text()
    quackapi.stdin.write(
        f"{load} SET threads = 2; {sql} FROM quackapi_serve({PORTS['quackapi']}, block := false, access_log := false, "
        "max_request_bytes := 200000000, max_response_bytes := 200000000);\n"
    )
    quackapi.stdin.flush()
    fastapi = subprocess.Popen(
        [*pin, sys.executable, "-m", "uvicorn", "fastapi_app:app", "--port", str(PORTS["fastapi"])]
        + ["--log-level", "warning", "--no-access-log"],
        cwd=HERE,
        env={**os.environ, "DUCKDB_THREADS": "2"},
    )
    return [quackapi, fastapi]


def main():
    binary, extension, results = sys.argv[1:4]
    repeats = int(sys.argv[4]) if len(sys.argv) > 4 else 100
    cores = os.cpu_count()
    servers = start(os.path.abspath(binary), extension, "0,1")
    os.sched_setaffinity(0, range(2, cores))
    try:
        connections = {}
        for server, port in PORTS.items():
            connections[server] = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
            for _ in range(300):
                try:
                    connections[server].request("GET", "/json?n=1")
                    if connections[server].getresponse().read():
                        break
                except OSError:
                    connections[server].close()
                    time.sleep(0.1)
        cases = [(s, path, n) for s in PORTS for n in SIZES for path in ("/json", "/arrow", "/arrow-stream")]
        cases += [(s, path, n) for s in PORTS for n in SIZES for path in ("/insert-json", "/insert-arrow")]
        payloads = {n: bodies(n) for n in SIZES}
        rows = []
        for repeat in range(-3, repeats):
            random.shuffle(cases)
            for server, path, n in cases:
                connection = connections[server]
                insert = path.startswith("/insert")
                began = time.perf_counter()
                if insert:
                    kind = "application/json" if path.endswith("json") else STREAM
                    connection.request("POST", path, payloads[n][path], {"Content-Type": kind})
                else:
                    connection.request("GET", f"{path}?n={n}")
                response = connection.getresponse()
                data = response.read()
                received = time.perf_counter()
                assert response.status == (201 if insert else 200), (server, path, n, data[:300])
                if insert:
                    assert str(n) in data.decode(), (server, path, data)
                else:
                    assert decode(path, data).num_rows == n
                decoded = time.perf_counter()
                if repeat >= 0:
                    size = len(payloads[n][path]) if insert else len(data)
                    rows.append([server, path, n, repeat, size, received - began, decoded - began])
        with open(results, "w", newline="") as out:
            writer = csv.writer(out)
            writer.writerow(["server", "path", "rows", "repeat", "bytes", "seconds", "seconds_with_decoding"])
            writer.writerows(rows)
        print(f"{'case':<24}{'rows':>8}{'MB':>8}  median ms: quackapi  fastapi   with decoding: quackapi  fastapi")
        for path in ("/json", "/arrow", "/arrow-stream", "/insert-json", "/insert-arrow"):
            for n in SIZES:
                of = {s: [r for r in rows if r[:3] == [s, path, n]] for s in PORTS}
                ms = [statistics.median(r[k] for r in of[s]) * 1000 for k in (5, 6) for s in PORTS]
                size = of["quackapi"][0][4] / 1e6
                print(f"{path:<24}{n:>8}{size:>8.2f}{ms[0]:>21.2f}{ms[1]:>9.2f}{ms[2]:>26.2f}{ms[3]:>9.2f}")
    finally:
        for server in servers:
            server.kill()
            server.wait()


if __name__ == "__main__":
    main()
