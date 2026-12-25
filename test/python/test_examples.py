"""Runs the commands shown in README.md and examples/orders/README.md and compares the answers.

Usage: test_examples.py <duckdb binary> [<quackapi extension>]

Every `curl` in a page's ```sh blocks must print exactly the `# ` lines below it, where `…` stands for any text.
`NAME=$(curl …)` sets a variable for the commands after it. Without the second argument, `LOAD quackapi` is left as
written, which is right for a duckdb that has quackapi linked in.

The tests of the larger examples, test_example_*.py, start their app and check its page with `App` below.
"""

import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from decimal import Decimal
from pathlib import Path
from urllib.parse import quote, urlencode

REPO = Path(__file__).resolve().parents[2]
BASE = "http://127.0.0.1:8000"


def local(sql):
    return sql.replace("INSTALL quackapi FROM community;\n", "").replace("LOAD quackapi;", LOAD)


def blocks(page, language):
    return re.findall(rf"^```{language}\n(.*?)^```", page, re.M | re.S)


def wait_until_ready(process, base=BASE, path="/healthz"):
    for _ in range(300):
        if process.poll() is not None:
            raise SystemExit(f"the server stopped with exit code {process.returncode}")
        try:
            return urllib.request.urlopen(f"{base}{path}", timeout=1).read()
        except OSError:
            time.sleep(0.1)
    raise SystemExit("the server did not answer within 30 seconds")


def check_curls(page, base=BASE):
    shell = re.sub(r"\\\n *", "", "\n".join(blocks(page, "sh"))).replace(BASE, base)
    commands = re.findall(r"^(?:(\w+)=\$\((curl .*)\)$|(curl .*)\n((?:#.*\n?)+))", shell, re.M)
    assert commands, "the page shows no curl commands"
    assert len(commands) == len(re.findall(r"\bcurl ", shell)), "the page has a curl without its answer"
    variables = dict(os.environ)
    for name, assigned, shown, expected in commands:
        command = (assigned or shown).replace("curl ", "curl -sS ", 1)
        ran = subprocess.run(["bash", "-c", command], env=variables, capture_output=True, text=True)
        assert ran.returncode in (0, 28), f"{command}\n{ran.stderr}"  # 28: --max-time ended a stream
        answer = ran.stdout.rstrip("\n")
        if name:
            assert answer, f"{command}\nprinted nothing"
            variables[name] = answer
            continue
        expected = re.sub(r"^# ?", "", expected.rstrip("\n"), flags=re.M)
        pattern = ".*".join(re.escape(part) for part in expected.split("…"))
        assert re.fullmatch(pattern, answer), f"{command}\nexpected {expected}\ngot      {answer}"
    return len(commands)


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Answer:
    def __init__(self, response):
        self.status, self.headers, self.text = response.status, response.headers, response.read().decode()

    @property
    def json(self):
        return json.loads(self.text, parse_float=Decimal)


class App:
    """A copy of examples/<example> in `folder`, served on a free port by the binary under test."""

    def __init__(self, example, folder, environment, port_variable):
        folder = Path(folder)
        folder.mkdir(exist_ok=True)
        self.folder = folder / example
        shutil.copytree(REPO / "examples" / example, self.folder)
        for script in self.folder.glob("*.sql"):
            script.write_text(local(script.read_text()))
        self.port = free_port()
        self.base = f"http://127.0.0.1:{self.port}"
        self.environment = {**os.environ, **environment, port_variable: str(self.port)}
        self.database = folder / f"{example}.duckdb"
        self.log = folder / f"{example}.log"
        self.process = None
        self.ready = "/healthz"

    def command(self, script):
        return [*SHELL, str(self.database), "-f", script]

    def run(self, script, **environment):
        """Runs one of the example's files to its end."""
        return subprocess.run(
            self.command(script),
            cwd=self.folder,
            env={**self.environment, **environment},
            capture_output=True,
            text=True,
            timeout=60,
        )

    def start(self, script="app.sql"):
        with self.log.open("a") as log:
            self.process = subprocess.Popen(
                self.command(script),
                cwd=self.folder,
                env=self.environment,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=log,
            )
        try:
            wait_until_ready(self.process, self.base, self.ready)
        except SystemExit as problem:
            self.stop()
            raise SystemExit(f"{problem}\n{self.log.read_text()[-4000:]}")
        return self

    def stop(self, how=signal.SIGTERM):
        if self.process.poll() is None:
            self.process.send_signal(how)
        return self.process.wait(timeout=30)

    def call(self, method, path, body=None, token=None, headers=None, form=None, raw=None):
        """One request. `body` is sent as JSON, `form` as a form, and `raw` as it is."""
        headers = dict(headers or {})
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if body is not None:
            raw = json.dumps(body)
            headers.setdefault("Content-Type", "application/json")
        elif form is not None:
            raw = urlencode(form)
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=60)
        try:
            connection.request(method, quote(path, safe="/?&=%:+"), raw, headers)
            return Answer(connection.getresponse())
        finally:
            connection.close()


class Checks:
    """Counts what holds, and goes on after a failure, so that one run shows them all."""

    def __init__(self):
        self.count = self.failed = 0

    def __call__(self, name, got, want):
        self.count += 1
        if got != want:
            self.failed += 1
            print(f"FAIL {name}\n     got  {got!r}\n     want {want!r}", flush=True)

    def finish(self, what, log):
        if self.failed:
            print(log.read_text()[-4000:])
            raise SystemExit(f"{what}: {self.failed} of {self.count} checks failed")
        print(f"{what}: {self.count} checks passed")


def quickstart():
    page = (REPO / "README.md").read_text().split("## Quickstart")[1].split("\n## ")[0]
    process = subprocess.Popen(SHELL, stdin=subprocess.PIPE, text=True)
    try:
        process.stdin.write(local(blocks(page, "sql")[0]))
        process.stdin.flush()
        wait_until_ready(process)
        return check_curls(page)
    finally:
        process.stdin.close()
        process.wait(timeout=30)


def start_app(folder):
    app = folder / "app.sql"
    app.write_text(local((REPO / "examples/orders/app.sql").read_text()))
    process = subprocess.Popen(
        [*SHELL, str(folder / "orders.duckdb"), "-f", str(app)],
        stdout=subprocess.PIPE,
        text=True,
    )
    wait_until_ready(process)
    return process


def stop_app(process):
    process.send_signal(signal.SIGINT)  # Ctrl-C
    printed, _ = process.communicate(timeout=30)
    assert BASE in printed, f"the app did not print its address: {printed!r}"


def orders_example():
    with tempfile.TemporaryDirectory() as name:
        folder = Path(name)
        process = start_app(folder)
        try:
            checked = check_curls((REPO / "examples/orders/README.md").read_text())
        finally:
            stop_app(process)
        process = start_app(folder)
        try:
            kept = urllib.request.urlopen(f"{BASE}/orders/1001").read().decode()
        finally:
            stop_app(process)
        assert '"customer":"ada"' in kept, f"the added order was lost on restart: {kept}"
        return checked


def readme_quotes_the_example():
    route = blocks((REPO / "README.md").read_text().split("## A complete example")[1], "sql")[0]
    assert route in (REPO / "examples/orders/app.sql").read_text(), "README.md quotes an outdated add_order route"


def function_examples():
    """Binds the example that duckdb_functions() shows for every function, without running it."""
    examples = json.loads(
        subprocess.run(
            [*SHELL, "-json"],
            input=f"""{LOAD}
SELECT DISTINCT function_name AS name, function_type AS type, examples[1] AS sql FROM duckdb_functions()
WHERE starts_with(function_name, 'quack');""",
            capture_output=True,
            text=True,
            check=True,
        ).stdout
    )
    for example in examples:
        sql = example["sql"]
        if not sql.startswith("CREATE "):
            sql = "EXPLAIN " + (f"SELECT {sql};" if example["type"] == "scalar" else sql)
        ran = subprocess.run(SHELL, input=f"{LOAD}\n{FOR_EXAMPLES}\n{sql}", capture_output=True, text=True)
        assert ran.returncode == 0 and "Error" not in ran.stderr, f"{example['name']}: {sql}\n{ran.stderr}"
    return len(examples)


# What the examples of duckdb_functions() expect to be there.
FOR_EXAMPLES = """
CREATE TABLE items (id INTEGER, name VARCHAR);
CREATE ROUTE items GET '/items' AS FROM items;
CREATE AUTH site AS API_KEY;
CREATE AUTH session AS JWT (SECRET 'a-secret-that-is-long-enough-for-this');
CREATE QUEUE mail;
"""


def use_binaries(arguments):
    """Takes the command line of a test: <duckdb binary> [<quackapi extension>]."""
    global DUCKDB, LOAD, SHELL
    DUCKDB = str(Path(arguments[1]).resolve())
    LOAD = f"LOAD '{Path(arguments[2]).resolve()}';" if len(arguments) > 2 else "LOAD quackapi;"
    SHELL = [DUCKDB, "-unsigned", "-no-agent", "-init", "/dev/null"]


if __name__ == "__main__":
    use_binaries(sys.argv)
    readme_quotes_the_example()
    print(f"README.md: {quickstart()} commands answer as shown")
    print(f"duckdb_functions(): {function_examples()} examples bind")
    print(f"examples/orders/README.md: {orders_example()} commands answer as shown, and added orders survive a restart")
