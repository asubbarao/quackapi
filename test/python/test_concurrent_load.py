"""Send every kind of request at once while routes change, servers restart and clients leave early.

Usage: python test/python/test_concurrent_load.py DUCKDB_BINARY QUACKAPI_EXTENSION [SECONDS]

The requests are the fuzzer's corpus (test/fuzz/corpus). Fails on a 5xx answer other than 503, on
a request that gets no answer, and when the server process does not exit cleanly. It is most useful
with a thread or address sanitizer build, whose reports end the process with an error.
"""

import collections
import random
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

FUZZ = Path(__file__).resolve().parent.parent / "fuzz"
CLIENTS = 16
RESTARTS = 3

# Run in turn on the server's own connection while the clients are busy.
ADMIN_SQL = """
CREATE OR REPLACE ROUTE changing GET '/changing' AS SELECT 1 AS n;
SELECT count(*) FROM quackapi_requests();
CREATE OR REPLACE TABLE items AS SELECT i AS id, 'item ' || i AS name FROM range(20) t(i);
SELECT count(*) FROM quackapi_routes();
CREATE OR REPLACE ROUTE changing GET '/changing' AS SELECT 'text' AS n, 2 AS m;
SELECT * FROM quackapi_telemetry_status();
DROP ROUTE changing;
SELECT status FROM quackapi_request('GET', '/items/1');
SELECT * FROM quackapi_servers();
""".strip().splitlines()


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def exchange(port, request, leave_early):
    """The first line of the answer, or None when the client left before reading it."""
    with socket.create_connection(("127.0.0.1", port), timeout=60) as client:
        client.sendall(request)
        if leave_early:
            return None
        client.shutdown(socket.SHUT_WR)
        answer = bytearray()
        try:
            while chunk := client.recv(65536):
                answer.extend(chunk)
        except ConnectionResetError:
            pass  # The server closed with part of a rejected request unread.
        return bytes(answer[:200]).split(b"\r\n")[0].decode("latin-1")


class Load:
    """Clients that send random corpus requests until stopped."""

    def __init__(self, port, requests, may_interrupt):
        self.port = port
        self.requests = requests
        self.may_interrupt = may_interrupt
        self.stopping = threading.Event()
        self.answers = collections.Counter()
        self.problems = []
        self.lock = threading.Lock()
        self.threads = [threading.Thread(target=self.run, args=(seed,)) for seed in range(CLIENTS)]
        for thread in self.threads:
            thread.start()

    def run(self, seed):
        choice = random.Random(seed)
        while not self.stopping.is_set():
            name, request = choice.choice(self.requests)
            leave_early = choice.random() < 0.1
            try:
                line = exchange(self.port, request, leave_early)
            except OSError as error:
                if not self.stopping.is_set():
                    self.problems.append(f"{name}: {error!r}")
                    return
                continue
            if line is None:
                continue
            status = line[9:12]
            with self.lock:
                self.answers[status] += 1
            if status[:1] == "5" and status != "503" and not self.may_interrupt:
                self.problems.append(f"{name}: {line}")

    def stop(self):
        self.stopping.set()
        for thread in self.threads:
            thread.join()


def main():
    binary, extension = sys.argv[1:3]
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 15
    requests = [(path.name, path.read_bytes()) for path in sorted((FUZZ / "corpus").iterdir())]
    requests.append(("changing", b"GET /changing HTTP/1.1\r\nHost: x\r\n\r\n"))
    static_dir = str(FUZZ / "static").replace("'", "''")
    extension = str(Path(extension).resolve()).replace("'", "''")

    server = subprocess.Popen(
        [binary, "-unsigned", "-bail", "-init", "/dev/null"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        text=True,
    )

    def run_sql(sql):
        server.stdin.write(sql + "\n")
        server.stdin.flush()

    problems = []
    answers = collections.Counter()
    try:
        run_sql(f"LOAD '{extension}';")
        run_sql((FUZZ / "routes.sql").read_text())
        for restart in range(RESTARTS):
            # These clients stop sending before they read, which cancel_on_disconnect takes for leaving:
            # it then interrupts the handler, and the answer nobody should be waiting for is a 500.
            cancel = restart == 1
            port = free_port()
            run_sql(
                f"SELECT * FROM quackapi_serve({port}, host := '127.0.0.1', static_dir := '{static_dir}', "
                "cors_origins := '*', access_log := false, log_query := true, request_ring := 100, "
                f"worker_threads := 8, http_client := 'httplib', cancel_on_disconnect := {str(cancel).lower()});"
            )
            ready_by = time.monotonic() + 120
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port), timeout=1).close()
                    break
                except OSError:
                    if server.poll() is not None or time.monotonic() > ready_by:
                        raise RuntimeError(f"the server did not start (exit code {server.poll()})")
                    time.sleep(0.1)
            load = Load(port, requests, may_interrupt=cancel)
            stop_at = time.monotonic() + seconds / RESTARTS
            while time.monotonic() < stop_at and server.poll() is None and not load.problems:
                for sql in ADMIN_SQL:
                    run_sql(sql)
                time.sleep(0.2)
            # Stop while the clients are still sending.
            load.stopping.set()
            # wait := true ends the extension's work for good, so only the last round may use it.
            last = restart == RESTARTS - 1
            run_sql(f"SELECT * FROM quackapi_stop({'wait := true' if last else port});")
            load.stop()
            problems += load.problems
            answers += load.answers
            if problems:
                break
        server.stdin.close()
        code = server.wait(timeout=120)
    except BrokenPipeError:
        code = server.wait(timeout=120)
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()
    for problem in problems[:20]:
        print("FAILED", problem)
    print("answers by status:", dict(sorted(answers.items())))
    if problems or code != 0:
        sys.exit(f"concurrent load failed: {len(problems)} bad answers, server exit code {code}")
    if not answers["200"]:
        sys.exit("concurrent load failed: no request succeeded")
    print("Concurrent load with route changes, restarts and early disconnects passed")


if __name__ == "__main__":
    main()
