"""Check quackapi_run and quackapi_run_lines over sockets: lines arrive while the program runs, and nothing is left of a
program whose request is over, for whatever reason it is over.

Usage: python test/python/test_run_programs.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import lzma
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

PORT = 29391
#: The programs here sleep for a time that nobody else would ask for, so that they can be found.
NAP = "7391"
SETUP = f"""
SET GLOBAL quackapi_run_programs = ['sh', 'echo', 'cat', 'env', 'sleep', 'wc', 'git', 'make', 'xz'];
CREATE ROUTE plain GET '/plain' AS SELECT 1 AS x;
CREATE ROUTE say GET '/say/:what' AS SELECT (quackapi_run(['echo', '-n', $what])).stdout AS said;
CREATE ROUTE count POST '/count' BODY BLOB AS
  SELECT (quackapi_run(['wc', '-c'], stdin := $body)).stdout::BIGINT AS bytes;
CREATE ROUTE descriptors GET '/descriptors' AS
  SELECT stdout FROM quackapi_run(['sh', '-c', 'exec 2>/dev/null; for f in /proc/$$/fd/*; do echo "${{f##*/}}"; done']);
CREATE ROUTE environment GET '/environment' AS SELECT stdout FROM quackapi_run(['env']);
CREATE ROUTE hangs GET '/hangs' TIMEOUT '1s' AS
  SELECT quackapi_run(['sh', '-c', 'sleep {NAP} & sleep {NAP}']) AS r;
CREATE ROUTE hangs_too GET '/hangs-too' TIMEOUT '1s' AS FROM quackapi_run(['sh', '-c', 'sleep {NAP} & sleep {NAP}']);
CREATE ROUTE waits GET '/waits' AS SELECT quackapi_run(['sleep', '{NAP}']) AS r;
CREATE ROUTE quiet GET '/quiet' FORMAT sse TIMEOUT '1s' AS
  FROM quackapi_run_lines(['sh', '-c', 'echo a; sleep {NAP}']);
CREATE ROUTE follow GET '/follow' FORMAT sse AS FROM quackapi_run_lines(['sh', '-c', 'echo a; sleep {NAP}']);
CREATE ROUTE floods GET '/floods' FORMAT sse AS
  FROM quackapi_run_lines(['sh', '-c', 'while echo {NAP}; do :; done']);
CREATE ROUTE build_sse GET '/build-sse' FORMAT sse TIMEOUT '1s' AS
  FROM quackapi_run_lines(['sh', '-c', 'for i in 1 2 3 4 5; do echo $i; sleep 0.4; done; exit 3']);
CREATE ROUTE build_ndjson GET '/build-ndjson' FORMAT ndjson WITH (stream := true) AS
  SELECT line, text, exit_code
  FROM quackapi_run_lines(['sh', '-c', 'for i in 1 2 3 4 5; do echo $i; sleep 0.4; done; exit 3'])
  WHERE stream <> 'stderr';
CREATE ROUTE build_arrow GET '/build-arrow' FORMAT arrow TIMEOUT '1s' WITH (stream := true) AS
  SELECT text FROM quackapi_run_lines(['sh', '-c', 'for i in 1 2 3 4 5; do echo $i; sleep 0.4; done']);
CREATE ROUTE job POST '/job' ASYNC AS
  SELECT exit_code, stdout FROM quackapi_run(['sh', '-c', 'sleep 0.5; echo done']);
CREATE ROUTE endless_job POST '/endless-job' ASYNC AS SELECT exit_code FROM quackapi_run(['sleep', '{NAP}']);
CREATE LANE one WITH (at_once = 1);
CREATE ROUTE in_lane GET '/in-lane' FORMAT sse AS
  FROM quackapi_run_lines(['sh', '-c', 'echo a; sleep {NAP}'], lane := 'one');
CREATE ROUTE lanes GET '/lanes' AS SELECT running, waiting FROM quackapi_lanes() WHERE name = 'one';
CREATE ROUTE heavy GET '/heavy' AS SELECT sum(sin(i)) AS s FROM range(1500000000) t(i);
"""


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def call(path, method="GET", body=None, headers=None):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.request(method, path, body, headers or {})
    answer = connection.getresponse()
    result = answer.status, answer.read()
    connection.close()
    return result


def napping():
    """The programs of this test that run or were not reaped."""
    found = []
    for entry in Path("/proc").glob("[0-9]*"):
        try:
            command = (entry / "cmdline").read_bytes().decode(errors="replace")
            parent = (entry / "stat").read_text().rsplit(")", 1)[1].split()
        except OSError:
            continue
        if NAP in command and "duckdb" not in command and "python" not in command:
            found.append(command)
        elif parent[0] == "Z" and int(parent[1]) == SERVER.pid:
            found.append(f"zombie {entry.name}")
    return found


def check_gone(why, within=3):
    end = time.time() + within
    while napping() and time.time() < end:
        time.sleep(0.02)
    check(not napping(), f"{why}: still there: {napping()}")


def guide_examples(folder):
    """The complete examples of the guide, with a project of this test in the place of /srv/app."""
    (folder / "Makefile").write_text("test:\n\t@echo compiling a.c\n\t@echo careful >&2\n\t@exit 2\n")
    git = [
        "git",
        "-c",
        "commit.gpgsign=false",
        "-c",
        "user.name=Ann",
        "-c",
        "user.email=ann@example.com",
        "-C",
        str(folder),
    ]
    for command in (["init", "-q"], ["add", "."], ["commit", "-q", "-m", "First, with a | and a 'quote'"]):
        subprocess.run([*git, *command], check=True)
    page = (Path(__file__).resolve().parents[2] / "docs/guide/run-programs.md").read_text()
    routes = [
        route.replace("/srv/app", str(folder))
        for block in re.findall(r"^```sql\n(.*?)^```", page, re.M | re.S)
        for route in re.findall(r"^CREATE (?:ROUTE|LANE) .*?;$", block, re.M | re.S)
    ]
    check(len(routes) == 7, f"the guide has {len(routes)} routes and lanes")
    return "\n".join(routes)


def start(binary, extension):
    global SERVER
    SERVER = subprocess.Popen(
        [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        text=True,
        env={**os.environ, "SERVER_PASSWORD": "hunter2"},
    )
    SERVER.stdin.write(
        f"LOAD '{extension}';\n{SETUP}\n{EXAMPLES}\n"
        f"FROM quackapi_serve({PORT}, block := false, cancel_on_disconnect := true, max_response_bytes := 8000000, "
        "drain_timeout_sec := 1);\n"
    )
    SERVER.stdin.flush()
    for _ in range(200):
        try:
            return call("/health")
        except OSError:
            time.sleep(0.1)
    raise SystemExit("the server did not start")


def arrivals(path):
    """The lines of an answer, and when each one came."""
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.request("GET", path)
    answer = connection.getresponse()
    began = time.time()
    lines = []
    while line := answer.readline().decode().strip() or answer.readline().decode().strip():
        lines.append((time.time() - began, json.loads(line.removeprefix("data: "))))
    connection.close()
    return lines


def check_values():
    for value, said in (("a", "a"), ("%24(id)", "$(id)"), ("%3B%20id", "; id"), ("%60id%60", "`id`"), ("a%00b", None)):
        status, body = call(f"/say/{value}")
        check((status, json.loads(body)) == (200, [{"said": said}]), f"{value}: {status} {body}")
    status, body = call("/count", "POST", b"\0\xff\n" * 1_000_000, {"Content-Type": "application/octet-stream"})
    check(json.loads(body) == [{"bytes": 3000000}], f"a posted body: {status} {body}")
    listed = json.loads(call("/descriptors")[1])[0]["stdout"].split()
    check(set(listed) <= {"0", "1", "2", "3", "10"}, f"the program got descriptors of the server: {listed}")
    check(b"hunter2" not in call("/environment")[1], "the program got the server's variables")


def check_guide():
    status, body = call("/commits")
    row = json.loads(body)[0]
    check((row["author"], row["subject"]) == ("Ann", "First, with a | and a 'quote'"), f"/commits: {status} {body}")
    for branch in ("nope", "--output=stolen", "--all"):
        status, body = call(f"/commits?branch={branch}")
        check(status == 404 and b"No such branch" in body, f"/commits?branch={branch}: {status} {body}")
    status, body = call("/words", "POST", b"three small words", {"Content-Type": "application/octet-stream"})
    check(json.loads(body) == [{"words": 3}], f"/words: {status} {body}")
    status, body = call("/compress", "POST", b"x" * 100_000, {"Content-Type": "application/octet-stream"})
    check(status == 200 and lzma.decompress(body) == b"x" * 100_000, f"/compress: {status} {body[:100]}")
    status, body = call("/build", "POST")
    rows = [json.loads(line[6:]) for line in body.decode().splitlines() if line.startswith("data: ")]
    check(rows[-1] == {"stream": "exit", "text": None, "exit_code": 2}, f"/build: {body}")
    check({"stream": "stdout", "text": "compiling a.c", "exit_code": None} in rows, f"/build: {body}")


def check_live():
    for path in ("/build-sse", "/build-ndjson"):
        lines = arrivals(path)
        check([row["text"] for _, row in lines] == ["1", "2", "3", "4", "5", None], f"{path}: {lines}")
        check(lines[-1][1]["exit_code"] == 3, f"{path}: the exit code is missing: {lines[-1]}")
        # Longer than TIMEOUT in total, which limits the wait for each piece.
        late = [round(came - i * 0.4, 2) for i, (came, _) in enumerate(lines)]
        check(max(late) - min(late) < 0.35, f"{path}: lines did not come one by one: {lines}")
    # A binary format sends a batch for each line, and does not run into the TIMEOUT either.
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.request("GET", "/build-arrow")
    answer, started, came = connection.getresponse(), time.monotonic(), []
    while answer.read1(65536):
        came.append(time.monotonic() - started)
    connection.close()
    check(len([at for at in came if at < 1.4]) >= 3, f"/build-arrow: lines did not come one by one: {came}")
    # Also while other queries want every thread.
    stop = [threading.Thread(target=lambda: call("/heavy")) for _ in range(os.cpu_count() + 1)]
    for thread in stop:
        thread.start()
    time.sleep(0.3)
    lines = arrivals("/build-sse")
    busy = any(thread.is_alive() for thread in stop)
    check(len(lines) == 6, f"on a busy server: {lines}")
    check(not busy or lines[0][0] < lines[-1][0] - 1, f"on a busy server, all lines came at the end: {lines}")
    for thread in stop:
        thread.join()


def open_and_leave(path, wait_for=b""):
    client = socket.create_connection(("127.0.0.1", PORT))
    client.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
    end = time.time() + 5
    if wait_for:
        seen = b""
        while wait_for not in seen:
            seen += client.recv(4096)
    while not napping() and time.time() < end:
        time.sleep(0.01)
    check(napping(), f"{path} did not start its program")
    client.close()


def check_stopped():
    for path in ("/hangs", "/hangs-too"):
        began = time.time()
        status, body = call(path)
        check(status == 504 and time.time() - began < 3, f"{path}: {status} {body} after {time.time() - began:.1f} s")
        check_gone(f"{path} after its deadline")
    open_until_closed("/quiet")
    check_gone("/quiet after its deadline")
    for path, text in (("/waits", b""), ("/follow", b'"a"'), ("/floods", NAP.encode())):
        open_and_leave(path, text)
        check_gone(f"{path} after the client left")
    # The one turn of a lane comes back, and nobody waits for it longer than the request may take.
    holder = threading.Thread(target=open_and_leave, args=("/in-lane", b'"a"'))
    holder.start()
    holder.join()
    check_gone("/in-lane after the client left")
    check(json.loads(call("/lanes")[1]) == [{"running": 0, "waiting": 0}], "the turn did not come back")
    together = [threading.Thread(target=call, args=(path,)) for path in ("/hangs", "/hangs-too") * 25]
    for thread in together:
        thread.start()
    for thread in together:
        thread.join()
    check_gone("50 at once")
    check(call("/plain")[0] == 200, "the server is broken afterwards")
    descriptors = Path(f"/proc/{SERVER.pid}/fd")
    pipes = [f for f in descriptors.iterdir() if os.path.lexists(f) and "pipe:" in os.readlink(f)]
    check(len(pipes) < 6, f"the server keeps {len(pipes)} pipes open")


def check_jobs():
    status, body = call("/job", "POST")
    job = json.loads(body)
    check(status == 202, f"{status} {body}")
    for _ in range(100):
        answer = json.loads(call(job["status_url"])[1])
        if answer["status"] == "done":
            break
        time.sleep(0.1)
    check(answer.get("result") == [{"exit_code": 0, "stdout": "done\n"}], f"job: {answer}")
    job = json.loads(call("/endless-job", "POST")[1])
    end = time.time() + 5
    while not napping() and time.time() < end:
        time.sleep(0.02)
    check(napping(), "the endless job did not start its program")
    call(job["status_url"], "DELETE")
    check_gone("a cancelled job")


def check_server_ends(binary, extension):
    # quackapi_stop, the end of the shell, and a server that is killed without a chance to clean up.
    for how in ("quackapi_stop", "leave", "kill"):
        if SERVER.poll() is not None:
            start(binary, extension)
        clients = [threading.Thread(target=open_until_closed, args=(p,)) for p in ("/waits", "/follow")]
        for thread in clients:
            thread.start()
        end = time.time() + 5
        while len(napping()) < 2 and time.time() < end:
            time.sleep(0.02)
        check(len(napping()) >= 2, "the programs did not start")
        if how == "quackapi_stop":
            SERVER.stdin.write("FROM quackapi_stop();\n")
            SERVER.stdin.flush()
        elif how == "leave":
            SERVER.stdin.close()
            SERVER.wait(30)
        else:
            SERVER.send_signal(signal.SIGKILL)
            SERVER.wait(30)
        if how == "kill":
            # The program itself goes with the server. What it started in turn may stay.
            deadline = time.time() + 3
            while any(c.startswith("sh") for c in napping()) and time.time() < deadline:
                time.sleep(0.02)
            check(not any(c.startswith("sh") for c in napping()), f"after a kill: {napping()}")
            subprocess.run(["pkill", "-f", f"^sleep {NAP}$"])
        else:
            check_gone(how, within=12)
        for thread in clients:
            thread.join()
        if how == "quackapi_stop":
            SERVER.stdin.close()
            SERVER.wait(30)


def open_until_closed(path):
    try:
        call(path)
    except (OSError, http.client.HTTPException):
        pass


def main():
    if not sys.platform.startswith("linux"):
        print("skipped: this test reads /proc")
        return
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    global EXAMPLES, SERVER
    SERVER = None
    try:
        with tempfile.TemporaryDirectory() as folder:
            EXAMPLES = guide_examples(Path(folder))
            start(binary, extension)
            check_guide()
        SERVER.stdin.close()
        SERVER.wait(30)
        start(binary, extension)
        check_values()
        check_live()
        check_stopped()
        check_jobs()
        check_server_ends(binary, extension)
    finally:
        if SERVER and SERVER.poll() is None:
            SERVER.kill()
    print("programs run without a shell, send lines as they come, and end with their request")


if __name__ == "__main__":
    main()
