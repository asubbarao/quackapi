"""Record and replay on a server that is busy with other requests.

Usage: python test/python/test_record_replay.py DUCKDB_BINARY QUACKAPI_EXTENSION

test/sql/quackapi_record.test and quackapi_replay.test have the rules. This checks what needs real connections:
recording from many threads within its size limit, and that requests which arrive during a replay on a copy of the
database still use the real one.
"""

import json
import subprocess
import sys
import threading
import urllib.request

PORT = 29383
CLIENTS = 8
MAX_BYTES = 200_000
SECRET = "hunter2-hunter2"


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class Shell:
    def __init__(self, binary):
        self.process = subprocess.Popen(
            [binary, "-unsigned", "-no-agent", "-init", "/dev/null", "-jsonlines", ":memory:"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )

    def query(self, sql):
        """The rows of `sql` as dictionaries."""
        self.process.stdin.write(f"{sql};\nSELECT 1 AS end_of_answer;\n")
        self.process.stdin.flush()
        rows = []
        for line in self.process.stdout:
            if line.startswith("{"):
                row = json.loads(line)
                if "end_of_answer" in row:
                    return rows
                rows.append(row)
        raise RuntimeError("The shell ended")


def send(path, body=None):
    request = urllib.request.Request(
        f"http://127.0.0.1:{PORT}{path}",
        data=None if body is None else json.dumps(body).encode(),
        headers={
            "Content-Type": "application/json",
            "Accept-Encoding": "gzip",
            "Authorization": f"Bearer {SECRET}",
        },
    )
    with urllib.request.urlopen(request, timeout=30) as response:
        return response.status


class Writers:
    """Clients that insert rows until told to stop. The numbers that were answered with 201 are in `written`."""

    def __init__(self, first, count_too):
        self.first, self.count_too = first, count_too
        self.stopped = threading.Event()
        self.written = []
        self.errors = []
        self.threads = [threading.Thread(target=self.run, args=(i,)) for i in range(CLIENTS)]
        for thread in self.threads:
            thread.start()

    def run(self, client):
        number = self.first + client
        try:
            while not self.stopped.is_set():
                check(send("/numbers", {"n": number, "password": SECRET}) == 201, "The insert failed")
                self.written.append(number)
                if self.count_too:
                    check(send("/count") == 200, "The count failed")
                number += CLIENTS
        except Exception as error:  # noqa: BLE001
            self.errors.append(error)

    def stop(self):
        self.stopped.set()
        for thread in self.threads:
            thread.join()
        check(not self.errors, f"Requests failed: {self.errors[:3]}")


def main():
    binary, extension = sys.argv[1:3]
    shell = Shell(binary)
    shell.query(f"LOAD '{extension}'")
    shell.query("CREATE TABLE numbers (n INTEGER)")
    shell.query("CREATE ROUTE add POST '/numbers' STATUS 201 AS INSERT INTO numbers VALUES ($n) RETURNING n")
    shell.query("CREATE ROUTE count GET '/count' AS SELECT count(*) AS n FROM numbers")
    shell.query("CREATE ROUTE fixed GET '/fixed' AS SELECT repeat('duck', 1000) AS text, 1 AS n")
    shell.query(f"FROM quackapi_serve({PORT}, access_log := false)")

    # Compressed on the way out, recorded as it was before that.
    shell.query("FROM quackapi_record(routes := ['fixed'])")
    send("/fixed")
    check(shell.query("SELECT length(answer) AS n FROM quackapi_recorded()") == [{"n": 4019}], "The answer is cut")
    check(shell.query("SELECT outcome FROM quackapi_replay()") == [{"outcome": "same"}], "The answer changed")

    # Many threads, and a limit that they reach.
    shell.query(f"FROM quackapi_record(max_bytes := {MAX_BYTES})")
    writers = Writers(0, count_too=True)
    while shell.query("FROM quackapi_record_status()")[0]["dropped"] < 200:
        pass
    writers.stop()
    status = shell.query("FROM quackapi_record_stop()")[0]
    check(0 < status["bytes"] <= MAX_BYTES, f"Over the limit: {status}")
    recorded = shell.query("SELECT count(*) AS n, count(DISTINCT id) AS ids FROM quackapi_recorded()")[0]
    check(recorded["n"] == recorded["ids"] == status["requests"], f"{recorded} is not {status}")
    check(status["requests"] + status["dropped"] == 2 * len(writers.written), f"Requests are missing: {status}")
    leaks = shell.query(f"SELECT count(*) AS n FROM quackapi_recorded() r WHERE contains(r::VARCHAR, '{SECRET}')")
    check(leaks == [{"n": 0}], "A secret was recorded")

    # Replays that write, while others write to the real database.
    shell.query("FROM quackapi_record(routes := ['count'])")
    for _ in range(5):
        send("/count")
    shell.query("FROM quackapi_record_stop()")
    shell.query("CREATE OR REPLACE ROUTE count GET '/count' AS INSERT INTO numbers VALUES (-1) RETURNING n")
    before = set(writers.written)
    writers = Writers(1_000_000, count_too=False)
    for _ in range(10):
        outcomes = shell.query("SELECT DISTINCT outcome FROM quackapi_replay(writes := true)")
        check(outcomes == [{"outcome": "changed"}], f"The replay did not run: {outcomes}")
    writers.stop()
    rows = {row["n"] for row in shell.query("SELECT n FROM numbers")}
    check(rows == before | set(writers.written), "The real database lost a write or has one from the replay")
    copies = shell.query("SELECT database_name FROM duckdb_databases() WHERE database_name LIKE 'quackapi_replay%'")
    check(not copies, f"Copies are left: {copies}")
    shell.process.kill()
    print("ok")


if __name__ == "__main__":
    main()
