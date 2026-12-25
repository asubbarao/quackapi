"""Definitions saved in a database file come back over HTTP after a restart, and only when asked for.

Usage: python test/python/test_saved_definitions.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from contextlib import contextmanager
from pathlib import Path


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def status(port, path, headers={}):
    # No proxy: the server is on this machine.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(
            urllib.request.Request(f"http://127.0.0.1:{port}{path}", headers=headers), timeout=5
        ) as response:
            return response.status, response.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode()


@contextmanager
def server(binary, extension, database, options, environment=None):
    port = free_port()
    sql = f"""
LOAD '{extension}';
FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', block := true {options});
"""
    with tempfile.TemporaryFile("w+") as errors:
        process = subprocess.Popen(
            [binary, "-unsigned", "-bail", str(database), "-c", sql],
            stdout=subprocess.DEVNULL,
            stderr=errors,
            env=environment,
        )
        try:
            deadline = time.monotonic() + 20
            while True:
                try:
                    status(port, "/health")
                    break
                except OSError:
                    assert process.poll() is None, "the server ended early"
                    assert time.monotonic() < deadline, "the server did not start"
                    time.sleep(0.05)
            errors.seek(0)
            yield port, errors.read()
        finally:
            process.terminate()
            process.wait(timeout=20)


def check_environment(binary, extension, directory):
    """SECRET getenv('NAME'): the name is saved, and the value is read again at each start."""
    database = Path(directory) / "environment.db"
    webhook_key = "whsec_" + "ab12" * 10
    environment = dict(os.environ, APP_SECRET="first-secret-value", APP_HOOKS=webhook_key)
    script = f"""
LOAD '{extension}';
CREATE AUTH site AS JWT (SECRET getenv('APP_SECRET'), COOKIE 'sid');
CREATE AUTH partner AS HMAC (STYLE standard, SECRET getenv('APP_HOOKS'));
CREATE WEBHOOK events SECRET getenv('APP_HOOKS');
CREATE LOGIN idp AT '/login' (ISSUER 'https://login.example', CLIENT_ID 'x', CLIENT_SECRET getenv('APP_SECRET'),
  CALLBACK 'https://app.example/login/callback', SESSION site);
CREATE ROUTE private GET '/private' REQUIRE site AS SELECT $claims_sub AS who;
CREATE ROUTE token GET '/token' AS SELECT quackapi_sign_token('site', '{{"sub":"ann"}}', 60) AS text;
CREATE ROUTE listings GET '/listings' AS
SELECT [(SELECT list(a::VARCHAR) FROM quackapi_auths() a), (SELECT list(w::VARCHAR) FROM quackapi_webhooks() w),
        (SELECT list(l::VARCHAR) FROM quackapi_logins() l), (SELECT list(s::VARCHAR) FROM quackapi_saved() s)] AS all;
FROM quackapi_save(include_secrets := true);
"""
    command = [binary, "-unsigned", "-bail", str(database), "-c", script]
    made = subprocess.run(command, check=True, capture_output=True, text=True, timeout=60, env=environment)
    assert "Not saved" not in made.stdout, made.stdout
    for value in ("first-secret-value", webhook_key):
        assert value not in made.stdout + made.stderr
        assert value.encode() not in database.read_bytes(), "the value is in the file"

    def token(port):
        return {"Authorization": "Bearer " + status(port, "/token")[1]}

    with server(binary, extension, database, ", restore := true", environment) as (port, errors):
        assert "restored" not in errors, errors
        old = token(port)
        assert status(port, "/private", old) == (200, '[{"who":"ann"}]')
        listings = status(port, "/listings")
        assert listings[0] == 200 and "APP_SECRET" in listings[1], listings
        assert "first-secret-value" not in listings[1] and webhook_key not in listings[1], listings

    # Another value in the environment is another secret, without any SQL.
    environment["APP_SECRET"] = "second-secret-value"
    with server(binary, extension, database, ", restore := true", environment) as (port, errors):
        assert status(port, "/private", old)[0] == 401
        assert status(port, "/private", token(port))[0] == 200

    # Without the variable, or with an empty one, everything that needs it is refused.
    del environment["APP_HOOKS"]
    environment["APP_SECRET"] = ""
    with server(binary, extension, database, ", restore := true", environment) as (port, errors):
        for kind, name, variable in (
            ("auth", "site", "APP_SECRET"),
            ("auth", "partner", "APP_HOOKS"),
            ("webhook", "events", "APP_HOOKS"),
            ("login", "idp", "APP_SECRET"),
        ):
            assert f'restored {kind} "{name}", but the environment variable {variable}' in errors, errors
        assert status(port, "/private", old)[0] == 401
        code, body = status(port, "/token")
        assert code >= 400 and "has no secret" in body, (code, body)
        assert status(port, "/login")[0] >= 400

    # That start did not forget the names.
    environment.update(APP_SECRET="first-secret-value", APP_HOOKS=webhook_key)
    with server(binary, extension, database, ", restore := true", environment) as (port, errors):
        assert "restored" not in errors, errors
        assert status(port, "/private", old)[0] == 200


def main():
    binary, extension = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    with tempfile.TemporaryDirectory() as directory:
        database = Path(directory) / "app.db"
        script = f"""
LOAD '{extension}';
CREATE TABLE items AS SELECT 1 AS id;
CREATE AUTH site AS JWT (SECRET 'only-in-memory');
CREATE ROUTE items GET '/items' AS SELECT id FROM items;
CREATE ROUTE private GET '/private' REQUIRE site AS SELECT 1 AS n;
CREATE ROUTE broken GET '/broken' AS SELECT * FROM items;
CREATE TYPE mood AS ENUM ('fine', 'poor');
CREATE ROUTE moods GET '/moods' RETURNS (m mood) AS SELECT $m::mood AS m;
FROM quackapi_save();
"""
        subprocess.run([binary, "-unsigned", "-bail", str(database), "-c", script], check=True, timeout=60)

        files = [path for path in Path(directory).iterdir() if path.is_file()]
        assert files and all(b"only-in-memory" not in path.read_bytes() for path in files)

        # Someone who only serves the file does not serve its saved routes, and is told about them.
        with server(binary, extension, database, "") as (port, errors):
            assert status(port, "/items")[0] == 404
            assert "restore := true" in errors, errors

        # Twice: the first restore must leave the saved definitions as they were.
        for _ in range(2):
            with server(binary, extension, database, ", restore := true") as (port, errors):
                assert status(port, "/items") == (200, '[{"id":1}]')
                assert status(port, "/private")[0] == 401
                assert 'restored auth "site", but its secret is not saved' in errors, errors

        # Read-only: restoring works, a change stays in memory, and writing the file is refused. This is not a
        # SQLLogic test because CI loads extensions at each open, and one of them creates objects.
        def read_only(sql):
            return subprocess.run(
                [binary, "-unsigned", "-bail", "-readonly", "-list", "-noheader", str(database), "-c"]
                + [f"LOAD '{extension}'; SELECT count(*) FROM quackapi_restore(); {sql}"],
                capture_output=True,
                text=True,
                timeout=60,
            )

        changed = read_only(
            "CREATE ROUTE temporary GET '/temporary' AS SELECT 1 AS n; "
            "SELECT count(*) || ' routes' FROM quackapi_routes(); SELECT count(*) || ' saved' FROM quackapi_saved();"
        )
        assert changed.returncode == 0, changed.stderr
        assert "5 routes" in changed.stdout and "5 saved" in changed.stdout, changed.stdout
        for call in ("quackapi_save()", "quackapi_forget()"):
            assert "is open read-only" in read_only(f"FROM {call};").stderr

        # A route that needs a type that is gone does not keep the others from coming back.
        with server(binary, extension, database, ", restore := true") as (port, errors):
            assert status(port, "/moods?m=fine") == (200, '[{"m":"fine"}]')
        subprocess.run([binary, "-bail", str(database), "-c", "DROP TYPE mood"], check=True, timeout=60)
        for _ in range(2):
            with server(binary, extension, database, ", restore := true") as (port, errors):
                assert status(port, "/items") == (200, '[{"id":1}]')
                assert status(port, "/moods?m=fine")[0] == 500
                assert 'restored route "moods", but' in errors and "mood" in errors, errors

        # The database is named after its file. A policy on a table outside main keeps protecting it under a new name.
        old, new = Path(directory) / "old_name.db", Path(directory) / "new_name.db"
        script = f"""
LOAD '{extension}';
CREATE SCHEMA shop;
CREATE TABLE shop.people AS SELECT 'alice' AS owner;
CREATE ROW ACCESS POLICY own_rows AS (owner VARCHAR) RETURNS BOOLEAN USING (owner = $claims_sub);
ALTER TABLE shop.people ADD ROW ACCESS POLICY own_rows ON (owner);
CREATE ROUTE people GET '/people' AS SELECT owner FROM shop.people;
FROM quackapi_save();
"""
        subprocess.run([binary, "-unsigned", "-bail", str(old), "-c", script], check=True, timeout=60)
        old.rename(new)
        with server(binary, extension, new, ", restore := true") as (port, errors):
            assert status(port, "/people")[0] == 403, errors

        # A start prints one line, and the whole list of settings only when asked.
        def start(options):
            port = free_port()
            sql = f"LOAD '{extension}'; FROM quackapi_serve({port}, http_client := 'httplib' {options}); FROM quackapi_stop({port});"
            done = subprocess.run([binary, "-unsigned", "-bail", "-c", sql], capture_output=True, text=True, timeout=60)
            # The shell prints a line of its own when a coding agent runs it.
            return port, [line for line in done.stderr.splitlines() if not line.startswith("duckdb agent mode")]

        port, lines = start("")
        assert len(lines) == 1 and f"serving on http://127.0.0.1:{port} (http_client httplib" in lines[0], lines
        assert start(", log_level := 'warn'")[1] == []
        assert any("worker_threads" in line for line in start(", log_level := 'debug'")[1])
        check_environment(binary, extension, directory)
    print("saved definitions: ok")


if __name__ == "__main__":
    main()
