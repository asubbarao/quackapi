"""Checks /openapi.json with the tools that read it, in both error formats.

- openapi-spec-validator finds nothing wrong with it.
- openapi-python-client makes a client of which every module can be imported.
- What the server answers is listed: its status, its headers, and a body that fits the schema.

Usage: uv run --with openapi-spec-validator==0.9.0 --with openapi-python-client==0.30.0 \
       python test/python/test_openapi_documents.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import jsonschema
from openapi_spec_validator import validate

DUCKDB, EXTENSION = (str(Path(name).resolve()) for name in sys.argv[1:3])
ROOT = Path(__file__).resolve().parents[2]
# What the examples read from the environment.
SECRETS = ("SHOP_ADMIN_EMAIL", "SHOP_ADMIN_PASSWORD", "SHOP_SECRET", "CHAT_SECRET", "CONDUIT_SECRET")

ROUTES = """
CREATE TYPE genre AS ENUM ('fiction', 'science');
CREATE TYPE author AS STRUCT(name VARCHAR, likes genre);
CREATE TABLE books (id INTEGER PRIMARY KEY, title VARCHAR NOT NULL, genre genre, author author, tags VARCHAR[]);
INSERT INTO books VALUES (1, 'Dune', 'fiction', NULL, NULL), (2, 'Cosmos', 'science', {'name': 'Carl', 'likes': 'science'}, ['a']);
CREATE AUTH keys AS API_KEY;
FROM quackapi_add_api_key('keys', 'full-key', 'ann', scopes := ['write']);
FROM quackapi_add_api_key('keys', 'weak-key', 'bob');
FROM quackapi_add_api_key('keys', 'small-key', 'cat', quota := 1, quota_per := 'day');
CREATE API FOR TABLE books WRITABLE;
CREATE ROUTE book GET '/book/:id' ENVELOPE object AS
  SELECT CASE WHEN $id::INTEGER > 2 THEN quackapi_error(404, 'No such book') ELSE title END AS title
  FROM (SELECT 1) LEFT JOIN books ON id = $id::INTEGER;
CREATE ROUTE search GET '/search' PARAM g genre DEFAULT NULL PARAM n INTEGER DEFAULT 10 LE 20 PAGINATE BY id AS
  SELECT * FROM books WHERE genre = $g OR $g IS NULL;
CREATE ROUTE simple POST '/simple' PARAM a INTEGER PARAM b VARCHAR DEFAULT 'x' AS SELECT $a AS a, $b AS b;
CREATE ROUTE add POST '/add' STATUS 201 REQUIRE keys SCOPE 'write' IDEMPOTENT PARAM id INTEGER PARAM title VARCHAR
  PARAM by author DEFAULT NULL AS INSERT INTO books VALUES ($id, $title, NULL, $by, NULL) RETURNING *;
CREATE ROUTE mine GET '/mine' REQUIRE keys RATE LIMIT 3 PER 60 BY key AS SELECT 1 AS x;
CREATE ROUTE maybe GET '/maybe/:id' AS
  SELECT 1 AS x, CASE WHEN $id = '1' THEN 200 ELSE 410 END AS response_status;
CREATE ROUTE job_status POST '/work' ASYNC AS SELECT 1 AS x;
"""

# method, path in the document, path, body, headers, expected status
KEY = "X-API-Key"
REQUESTS = [
    ("GET", "/book/{id}", "/book/1", None, {}, 200),
    ("GET", "/book/{id}", "/book/9", None, {}, 404),
    ("GET", "/book/{id}", "/book/x", None, {}, 422),
    ("GET", "/search", "/search", None, {}, 200),
    ("GET", "/search", "/search?limit=1", None, {}, 200),
    ("GET", "/search", "/search?g=poetry&n=99", None, {}, 422),
    ("POST", "/simple", "/simple", {"a": 1}, {}, 200),
    ("POST", "/simple", "/simple", {"a": "x"}, {}, 422),
    ("POST", "/add", "/add", {"id": 3, "title": "Emma"}, {}, 401),
    ("POST", "/add", "/add", {"id": 3, "title": "Emma"}, {KEY: "weak-key"}, 403),
    ("POST", "/add", "/add", {"id": 3, "title": "Emma", "by": {"name": "Jane"}}, {KEY: "full-key"}, 201),
    ("POST", "/add", "/add", {"id": 3, "title": "Emma"}, {KEY: "full-key"}, 409),
    ("POST", "/add", "/add", {"id": 4, "title": "Persuasion"}, {KEY: "full-key", "Idempotency-Key": " "}, 400),
    ("POST", "/add", "/add", {"id": 4, "title": "Persuasion"}, {KEY: "full-key", "Idempotency-Key": "1"}, 201),
    ("POST", "/add", "/add", {"id": 5, "title": "Persuasion"}, {KEY: "full-key", "Idempotency-Key": "1"}, 422),
    ("GET", "/mine", "/mine", None, {KEY: "small-key"}, 200),
    ("GET", "/mine", "/mine", None, {KEY: "small-key"}, 429),
    ("GET", "/mine", "/mine", None, {KEY: "full-key"}, 200),
    ("GET", "/mine", "/mine", None, {KEY: "full-key"}, 200),
    ("GET", "/mine", "/mine", None, {KEY: "full-key"}, 200),
    ("GET", "/mine", "/mine", None, {KEY: "full-key"}, 429),
    ("GET", "/maybe/{id}", "/maybe/1", None, {}, 200),
    ("GET", "/maybe/{id}", "/maybe/2", None, {}, 410),
    ("GET", "/books", "/books", None, {}, 200),
    ("GET", "/books/{id}", "/books/99", None, {}, 404),
    ("POST", "/books", "/books", {"id": 1, "title": "Dune"}, {}, 409),
    ("POST", "/work", "/work", None, {}, 202),
    ("GET", "/jobs/{job_id}", "/jobs/nothing", None, {}, 404),
]


class Server:
    def __init__(self, sql, error_format, folder=ROOT):
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.log = tempfile.TemporaryFile("w+")
        self.process = subprocess.Popen(
            [DUCKDB, "-unsigned", "-no-agent", "-init", "/dev/null"],
            stdin=subprocess.PIPE,
            stdout=self.log,
            stderr=self.log,
            text=True,
            cwd=folder,
            env={**os.environ, **{name: "at-least-32-characters-of-a-test-secret" for name in SECRETS}},
        )
        self.process.stdin.write(f"LOAD '{EXTENSION}';\n{sql}\nFROM quackapi_serve({self.port}, ")
        self.process.stdin.write(f"http_client := 'httplib', error_format := '{error_format}');\n")
        self.process.stdin.flush()

    def ask(self, method, path, body=None, headers={}):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        headers = dict(headers)
        if body is not None:
            headers["Content-Type"] = "application/json"
        connection.request(method, path, None if body is None else json.dumps(body), headers)
        response = connection.getresponse()
        return response.status, response.headers, response.read()

    def document(self):
        for _ in range(300):
            try:
                return json.loads(self.ask("GET", "/openapi.json")[2])
            except ConnectionError:
                time.sleep(0.1)
        self.log.seek(0)
        raise SystemExit("the server did not start:\n" + self.log.read())

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.stdin.close()
        self.process.wait(timeout=60)


def check_client(document, name):
    with tempfile.TemporaryDirectory() as folder:
        source = Path(folder, "openapi.json")
        source.write_text(json.dumps(document))
        command = [sys.executable, "-m", "openapi_python_client", "generate", "--meta", "none"]
        command += ["--path", str(source), "--output-path", str(Path(folder, "client"))]
        made = subprocess.run(command, capture_output=True, text=True, cwd=folder)
        output = made.stdout + made.stderr
        assert made.returncode == 0 and "WARNING" not in output, f"{name}: {output}"
        modules = [
            ".".join(path.relative_to(folder).with_suffix("").parts)
            for path in sorted(Path(folder, "client").rglob("*.py"))
        ]
        script = "import importlib, sys\nfor name in sys.argv[1:]: importlib.import_module(name)"
        used = subprocess.run([sys.executable, "-c", script, *modules], capture_output=True, text=True, cwd=folder)
        assert used.returncode == 0, f"{name}: {used.stderr}"
        return modules


def check_document(document, name):
    validate(document)
    ids = [operation["operationId"] for path in document["paths"].values() for operation in path.values()]
    assert len(ids) == len(set(ids)), f"{name}: an operationId twice in {ids}"


def check_answers(server, document, error_format):
    for method, template, path, body, headers, expected in REQUESTS:
        status, answered, content = server.ask(method, path, body, headers)
        what = f"{error_format}: {method} {path} answered {status} {content[:200]}"
        assert status == expected, f"{what}, expected {expected}"
        described = document["paths"][template][method.lower()]["responses"].get(str(status))
        assert described, f"{what}, which is not listed"
        media_type = answered["Content-Type"].split(";")[0]
        assert media_type in described["content"], f"{what} as {media_type}, listed is {described}"
        schema = {**described["content"][media_type]["schema"], "components": document["components"]}
        jsonschema.Draft202012Validator(schema).validate(json.loads(content))
        for header in ("WWW-Authenticate", "Retry-After", "Link", "Location"):
            assert header not in answered or header in described.get("headers", {}), f"{what} with {header}"


def example_sql(path):
    # What needs another extension fails, and the rest of the file still makes a server: .bail would end the shell.
    sql = re.sub(r"(?ms)^(SELECT \* )?FROM quackapi_serve\(.*?;$", "", path.read_text())
    return re.sub(r"(?m)^(LOAD quackapi;|\.bail on)$", "", sql)


def main():
    for error_format in ("detail", "problem"):
        with Server(ROUTES, error_format) as server:
            document = server.document()
            check_document(document, error_format)
            modules = check_client(document, error_format)
            assert {"client.models.genre", "client.models.author"} <= set(modules), modules
            check_answers(server, document, error_format)
        print(f"ok: {len(REQUESTS)} answers are as described with error_format {error_format}")
        for path in sorted([*ROOT.glob("examples/*.sql"), *ROOT.glob("examples/*/app.sql")]):
            with Server(example_sql(path), error_format, path.parent) as server:
                document = server.document()
                check_document(document, str(path))
                check_client(document, str(path))
            print(f"ok: {path.relative_to(ROOT)} with error_format {error_format}")


if __name__ == "__main__":
    main()
