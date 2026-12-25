"""Runs the commands shown in README.md and examples/orders/README.md and compares the answers.

Usage: test_examples.py <duckdb binary> [<quackapi extension>]

Every `curl` in a page's ```sh blocks must print exactly the `# ` line below it. Without the second argument,
`LOAD quackapi` is left as written, which is right for a duckdb that has quackapi linked in.
"""

import json
import re
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BASE = "http://127.0.0.1:8000"


def local(sql):
    return sql.replace("INSTALL quackapi FROM community;\n", "").replace("LOAD quackapi;", LOAD)


def blocks(page, language):
    return re.findall(rf"^```{language}\n(.*?)^```", page, re.M | re.S)


def wait_until_ready(process):
    for _ in range(300):
        if process.poll() is not None:
            raise SystemExit(f"the server stopped with exit code {process.returncode}")
        try:
            return urllib.request.urlopen(f"{BASE}/healthz", timeout=1).read()
        except OSError:
            time.sleep(0.1)
    raise SystemExit("the server did not answer within 30 seconds")


def check_curls(page):
    pairs = re.findall(r"^(curl .*)\n# (.*)$", "\n".join(blocks(page, "sh")), re.M)
    assert pairs, "the page shows no curl commands"
    for command, expected in pairs:
        answer = subprocess.run(["bash", "-c", f"{command} -sS"], capture_output=True, text=True, check=True).stdout
        assert answer == expected, f"{command}\nexpected {expected}\ngot      {answer}"
    return len(pairs)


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


if __name__ == "__main__":
    DUCKDB = str(Path(sys.argv[1]).resolve())
    LOAD = f"LOAD '{Path(sys.argv[2]).resolve()}';" if len(sys.argv) > 2 else "LOAD quackapi;"
    SHELL = [DUCKDB, "-unsigned", "-no-agent", "-init", "/dev/null"]
    readme_quotes_the_example()
    print(f"README.md: {quickstart()} commands answer as shown")
    print(f"duckdb_functions(): {function_examples()} examples bind")
    print(f"examples/orders/README.md: {orders_example()} commands answer as shown, and added orders survive a restart")
