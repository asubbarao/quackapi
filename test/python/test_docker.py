"""Checks the Docker image: the commands in docs/guide/docker.md, the orders example, and how a container fails.

Usage: test_docker.py <image>
"""

import json
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from test_examples import BASE, REPO, blocks, check_curls

IMAGE = sys.argv[1]
GUIDE = (REPO / "docs/guide/docker.md").read_text()
ORDERS = REPO / "examples/orders"
PORT = ["-p", "127.0.0.1:8000:8000"]
HELLO = "CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;\n"


def docker(*args):
    return subprocess.run(["docker", *args], check=True, capture_output=True, text=True).stdout.strip()


def state(container):
    return json.loads(docker("inspect", "--format", "{{json .State}}", container))


def logs(container):
    done = subprocess.run(["docker", "logs", container], check=True, capture_output=True, text=True)
    return done.stdout + done.stderr


class Container:
    """A container of the image that runs app.sql, removed at the end."""

    def __init__(self, app, *options):
        self.args = ["-v", f"{app}:/app/app.sql:ro", *options, IMAGE]

    def __enter__(self):
        self.id = docker("run", "-d", *self.args)
        return self.id

    def __exit__(self, *_):
        docker("rm", "-f", "-v", self.id)


def wait_for_health(container, expected="healthy"):
    for _ in range(300):
        now = state(container)
        assert now["Running"], f"the container stopped:\n{logs(container)}"
        if now["Health"]["Status"] == expected:
            return
        time.sleep(0.1)
    raise SystemExit(f"not {expected} within 30 seconds: {now['Health']}\n{logs(container)}")


def stop(container):
    """Docker kills a container that ignores its stop signal, which gives status 137."""
    docker("stop", container)
    code = state(container)["ExitCode"]
    assert code == 0, f"docker stop gave status {code}:\n{logs(container)}"


def guide(folder):
    app = folder / "app.sql"
    app.write_text(blocks(GUIDE, "sql")[0])
    data = folder / "data"
    data.mkdir()
    # The tightest way to run it: files only in the mounted folder, as an ordinary user, with no privileges.
    owner = f"{data.stat().st_uid}:{data.stat().st_gid}" if data.stat().st_uid else "0:0"
    tight = ["-v", f"{data}:/data", "--user", owner, "--read-only", "--cap-drop", "ALL"]
    with Container(app, *PORT, *tight) as container:
        wait_for_health(container)
        checked = check_curls(GUIDE)
        stop(container)
    assert (data / "app.duckdb").exists()
    return checked


def orders():
    volume = docker("volume", "create")
    try:
        with Container(ORDERS / "app.sql", *PORT, "-v", f"{volume}:/data") as container:
            wait_for_health(container)
            checked = check_curls((ORDERS / "README.md").read_text())
            stop(container)
        with Container(ORDERS / "app.sql", *PORT, "-v", f"{volume}:/data") as container:
            wait_for_health(container)
            kept = subprocess.run(["curl", "-sS", f"{BASE}/orders/1001"], capture_output=True, text=True).stdout
            assert '"customer":"ada"' in kept, f"the added order was lost: {kept}"
            stop(container)
        return checked
    finally:
        docker("volume", "rm", volume)


def fails(folder, name, sql, message):
    app = folder / f"{name}.sql"
    app.write_text(sql)
    with Container(app) as container:
        code = docker("wait", container)
        printed = logs(container)
        assert code == "1" and message in printed, f"{name}: status {code}\n{printed}"


def loopback_is_unhealthy(folder):
    app = folder / "loopback.sql"
    app.write_text(HELLO + "FROM quackapi_serve(8000, block := true);\n")
    # Failures during the start period do not count, and 0 would mean the image's own.
    with Container(app, "--health-start-period=1ms", "--health-interval=1s", "--health-retries=5") as container:
        wait_for_health(container, "unhealthy")
        stop(container)


def built_as_declared():
    user = docker("inspect", "--format", "{{.Config.User}}", IMAGE)
    assert user not in ("", "0", "root"), f"the image runs as {user!r}"
    query = "SELECT source_id FROM pragma_version()"
    built = docker("run", "--rm", IMAGE, ":memory:", "-noheader", "-list", "-c", query)
    pinned = subprocess.run(
        ["git", "rev-parse", "HEAD:duckdb"], cwd=REPO, check=True, capture_output=True, text=True
    ).stdout
    assert built and pinned.startswith(built), f"DUCKDB_COMMIT is {built}, the submodule is {pinned}"


def commands(folder):
    print(f"docs/guide/docker.md: {guide(folder)} commands answer as shown")
    print(f"examples/orders/README.md: {orders()} commands answer as shown, and added orders survive")


if __name__ == "__main__":
    built_as_declared()
    with tempfile.TemporaryDirectory() as name, ThreadPoolExecutor() as pool:
        folder = Path(name)
        # Only commands() publishes port 8000, so the rest can run beside it.
        checks = [
            pool.submit(commands, folder),
            pool.submit(loopback_is_unhealthy, folder),
            pool.submit(fails, folder, "broken", HELLO + "SELEC 1;\n", "Parser Error"),
            pool.submit(fails, folder, "no_block", HELLO + "FROM quackapi_serve(8000);\n", "does not wait for it"),
        ]
        for check in checks:
            check.result()
    print("a broken app.sql stops the container, and a server on 127.0.0.1 is unhealthy")
