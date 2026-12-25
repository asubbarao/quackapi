"""Ask the same shop, built with FastAPI (app.py) and with Quackapi (app.sql), the same questions.

Usage: uv run --with-requirements test/side_by_side/requirements.txt \\
           python test/side_by_side/compare.py DUCKDB_BINARY QUACKAPI_EXTENSION [--minutes 0] [--markdown FILE]

Fails when Quackapi gives a wrong answer. FastAPI's answers are reported, not required. --minutes adds start-up time,
memory, and a run of mixed requests of that length against each server.
"""

import argparse
import asyncio
import base64
import gzip
import http.client
import http.server
import json
import re
import signal
import statistics
import subprocess
import sys
import threading
import time
from collections import Counter
from datetime import datetime, timezone
from importlib.metadata import version
from pathlib import Path

import websockets

HERE = Path(__file__).parent
QUACKAPI_PORT, FASTAPI_PORT, OLD_SHOP_PORT = 29381, 29382, 29394
JSON = {"Content-Type": "application/json"}
FORM = {"Content-Type": "application/x-www-form-urlencoded"}
STAFF = {"X-API-Key": "staff-key"}
BOOK = {"title": "Odes", "isbn": "9780000000001", "genre": "poetry", "price": 5}


class Server:
    """One running app, started and stopped by us."""

    def __init__(self, name, port, command, script=None):
        self.name, self.port = name, port
        started = time.monotonic()
        self.process = subprocess.Popen(
            command,
            cwd=HERE,
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        if script:
            self.process.stdin.write(script)
            self.process.stdin.flush()
        while True:
            try:
                self.ask("GET", "/page")
                break
            except OSError:
                if self.process.poll() is not None or time.monotonic() - started > 30:
                    raise RuntimeError(f"{name} did not start") from None
                time.sleep(0.002)
        self.startup_ms = (time.monotonic() - started) * 1000

    def ask(self, method, path, body=None, headers=None, timeout=20):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        try:
            connection.request(method, path, body, headers or {})
            response = connection.getresponse()
            return Answer(response.status, response.headers, response.read())
        finally:
            connection.close()

    def stop(self):
        self.process.kill()
        self.process.wait()


class Answer:
    def __init__(self, status, headers, body):
        self.status, self.headers, self.body = status, headers, body

    def json(self):
        return json.loads(self.body)

    def error(self):
        """Where a 422 says the first mistake is, and what it says about it."""
        detail = self.json()["detail"][0]
        return detail["loc"], detail["msg"]


def quackapi(arguments):
    script = f"LOAD '{Path(arguments.extension).resolve()}';\n{(HERE / 'app.sql').read_text()}\n"
    # The shop calls nobody, so there is no need to look for a faster client for outgoing calls, which may download one.
    script += f"FROM quackapi_serve({QUACKAPI_PORT}, http_client := 'httplib', cors_origins := 'https://shop.example', trusted_hosts := '127.0.0.1, localhost', security_headers := true, access_log := false);\n"
    command = [
        str(Path(arguments.duckdb).resolve()),
        "-unsigned",
        "-no-agent",
        "-bail",
        "-init",
        "/dev/null",
        ":memory:",
    ]
    return Server("Quackapi", QUACKAPI_PORT, command, script)


def fastapi(_):
    options = ["--port", str(FASTAPI_PORT), "--no-access-log", "--log-level", "error"]
    return Server("FastAPI", FASTAPI_PORT, [sys.executable, "-m", "uvicorn", "app:app", *options])


CHECKS = []


def check(topic, question):
    def add(function):
        CHECKS.append((topic, question, function))
        return function

    return add


# Each check returns True when the server does what the question says.


@check("Requests", "A wrong type in the path is a 422 that names the parameter")
def wrong_type(server):
    answer = server.ask("GET", "/books/one")
    return (
        answer.status == 422
        and answer.json()["detail"][0]["type"] == "int_parsing"
        and answer.error()
        == (
            ["path", "id"],
            "Input should be a valid integer, unable to parse string as an integer",
        )
    )


@check("Requests", "All mistakes in a body come back at once, in order")
def all_mistakes(server):
    answer = server.ask("POST", "/books", json.dumps({"title": "", "isbn": "1", "genre": "prose", "price": -1}), JSON)
    places = [detail["loc"] for detail in answer.json()["detail"]]
    return answer.status == 422 and places == [["body", name] for name in ("title", "isbn", "genre", "price")]


@check("Requests", "A mistake deep inside a body is named at its exact place")
def nested_mistake(server):
    order = {"customer": "ann", "items": [{"book": 1, "quantity": 2}, {"book": 2, "quantity": "lots"}, {"book": 3}]}
    answer = server.ask("POST", "/orders", json.dumps(order), JSON)
    places = [detail["loc"] for detail in answer.json()["detail"]]
    return answer.status == 422 and places == [["body", "items", 1, "quantity"], ["body", "items", 2, "quantity"]]


@check("Requests", "A rule over a whole nested body, with its own message")
def body_rule(server):
    def order(quantity):
        body = {"customer": "ann", "items": [{"book": 1, "quantity": quantity}, {"book": 2, "quantity": 1}]}
        return server.ask("POST", "/orders", json.dumps(body), JSON)

    refused = order(100)
    return order(2).json() == {"books": 3} and (refused.status, refused.json()) == (
        422,
        {"detail": "Order 1 to 100 books"},
    )


@check("Requests", "A value outside an enum is refused, with the allowed values")
def enum(server):
    answer = server.ask("GET", "/books?genre=prose")
    return answer.status == 422 and "'fiction', 'science' or 'poetry'" in answer.error()[1]


@check("Requests", "A repeated query value becomes a list (?genre=a&genre=b)")
def repeated(server):
    answer = server.ask("GET", "/books?genre=fiction&genre=science")
    return [book["title"] for book in answer.json()] == ["Dune", "Cosmos"]


@check("Requests", "Dates are parsed, and 31 February is refused")
def dates(server):
    good = server.ask("GET", "/books?since=1970-01-01").json()
    return [book["id"] for book in good] == [2] and server.ask("GET", "/books?since=1970-02-31").status == 422


@check("Requests", "A path parameter can hold slashes")
def path_rest(server):
    return server.ask("GET", "/files/a/b.txt").json() == {"name": "a/b.txt"}


@check("Requests", "A path that climbs out with .. is refused before the handler sees it")
def traversal(server):
    return server.ask("GET", "/files/%2e%2e/%2e%2e/etc/passwd").status == 404


@check("Requests", "A 64 MB body is refused without any setting")
def huge_body(server):
    try:
        return server.ask("POST", "/books", b" " * (64 << 20), JSON).status == 413
    except OSError:
        return True  # It hung up while we were still sending.


@check("Requests", "File upload")
def upload(server):
    body = '--x\r\nContent-Disposition: form-data; name="file"; filename="a.txt"\r\n\r\nhello\r\n--x--\r\n'
    answer = server.ask("POST", "/upload", body, {"Content-Type": "multipart/form-data; boundary=x"})
    return answer.json() == {"name": "a.txt", "size": 5}


@check("Requests", "Several files in one field")
def uploads(server):
    part = '--x\r\nContent-Disposition: form-data; name="photos"; filename="{}"\r\n\r\nhello\r\n'
    send = {"Content-Type": "multipart/form-data; boundary=x"}
    good = server.ask("POST", "/photos", part.format("a") + part.format("b") + "--x--\r\n", send)
    many = server.ask("POST", "/photos", part.format("a") * 4 + "--x--\r\n", send)
    return good.json() == {"names": ["a", "b"], "size": 10} and many.status == 422


@check("Requests", "A field that nobody asked for is refused, on routes that say so")
def extra(server):
    answer = server.ask("POST", "/loans", json.dumps({"id": 9, "reader": "ann", "books": [1], "due": 1}), JSON)
    return answer.status == 422 and answer.error()[0] == ["body", "due"]


@check("Requests", "Several statements that all happen or none does")
def transaction(server):
    def lend(number, books):
        return server.ask("POST", "/loans", json.dumps({"id": number, "reader": "ann", "books": books}), JSON)

    good, bad = lend(1, [1]), lend(2, [1, 12345])
    return (good.status, good.json()) == (201, {"id": 1, "books": 1}) and (
        bad.status == 409 and server.ask("GET", "/loans").json() == {"loans": 1}
    )


@check("Answers", "Create: 201 with the new row and its Location")
def create(server):
    answer = server.ask("POST", "/books", json.dumps(BOOK), JSON)
    book = answer.json()
    return answer.status == 201 and answer.headers["Location"] == f"/books/{book['id']}" and book["title"] == "Odes"


@check("Answers", "A duplicate is a 409")
def duplicate(server):
    return server.ask("POST", "/books", json.dumps(BOOK), JSON).status == 409


@check("Answers", "The handler picks 404 and its message at run time")
def missing(server):
    answer = server.ask("GET", "/books/999")
    return (answer.status, answer.json()) == (404, {"detail": "No book 999"})


@check("Answers", "A decimal column is a JSON number")
def decimals(server):
    return server.ask("GET", "/books/1").json()["price"] == 9.99


@check("Answers", "Cookies are read and set")
def cookies(server):
    answer = server.ask("GET", "/visit", headers={"Cookie": "seen=yes"})
    return answer.json() == [{"seen": "yes"}] and "HttpOnly" in answer.headers["Set-Cookie"]


@check("Answers", "Large answers are compressed when the client asks")
def compression(server):
    answer = server.ask("GET", "/openapi.json", headers={"Accept-Encoding": "gzip"})
    return answer.headers["Content-Encoding"] == "gzip" and b"openapi" in gzip.decompress(answer.body)


@check("Answers", "The same URL as CSV, by asking for text/csv")
def negotiation(server):
    answer = server.ask("GET", "/books", headers={"Accept": "text/csv"})
    return answer.body.startswith(b"id,title,")


@check("Answers", "A CSV export arrives while the query still runs")
def export(server):
    connection = http.client.HTTPConnection("127.0.0.1", server.port, timeout=20)
    connection.request("GET", "/export.csv?rows=100000000")
    try:
        return connection.getresponse().read(40).startswith(b"id,title,price\n0,Book 0,0\n")
    finally:
        connection.close()


@check("Answers", "Server-sent events")
def events(server):
    answer = server.ask("GET", "/prices")
    data = [json.loads(line[6:]) for line in answer.body.decode().splitlines() if line.startswith("data: ")]
    return answer.headers["Content-Type"].startswith("text/event-stream") and data[0] == {"id": 1, "price": 9.99}


@check("Answers", "Server-sent events as the answer to a POST")
def posted_events(server):
    answer = server.ask("POST", "/count", '{"upto": 2}', JSON)
    events = [
        dict(line.split(": ", 1) for line in event.split("\n")) for event in answer.body.decode().split("\n\n")[:-1]
    ]
    return [(event["event"], json.loads(event["data"])) for event in events] == [("tick", {"n": 0}), ("tick", {"n": 1})]


@check("Answers", "An error page of your own")
def error_page(server):
    page = server.ask("GET", "/nowhere", headers={"Accept": "text/html"})
    other = server.ask("GET", "/nowhere")
    return (page.status, page.body) == (404, b"<h1>Nothing here</h1>") and other.json() == {"detail": "Not Found"}


@check("Answers", "WebSocket")
def websocket(server):
    async def talk():
        async with websockets.connect(f"ws://127.0.0.1:{server.port}/echo", proxy=None) as socket:
            await socket.send("hi")
            return json.loads(await socket.recv())

    return asyncio.run(talk()) == {"said": "HI"}


@check("Answers", "500 WebSockets open at once, and the server still answers others")
def many_websockets(server):
    async def talk():
        sockets = []
        try:
            for _ in range(500):
                socket = await websockets.connect(f"ws://127.0.0.1:{server.port}/echo", proxy=None, open_timeout=5)
                sockets.append(socket)
                await socket.send("hi")
                await asyncio.wait_for(socket.recv(), 5)
            return (await asyncio.to_thread(server.ask, "GET", "/books/1")).status == 200
        finally:
            for socket in sockets:
                socket.transport.abort()

    return asyncio.run(talk())


def graphql(server, query, variables=None):
    return server.ask("POST", "/graphql", json.dumps({"query": query, "variables": variables}), JSON).json()


@check("GraphQL", "Rows inside rows: essays, their authors, and those authors' essays")
def nested(server):
    query = "query ($n: Int!) { essays(limit: $n) { title author { name essays(limit: 100) { id } } } }"
    essays = graphql(server, query, {"n": 3})["data"]["essays"]
    return (essays[0]["title"], essays[0]["author"]["name"], len(essays[0]["author"]["essays"])) == (
        "Essay 1",
        "Author 2",
        20,
    )


@check("GraphQL", "A mutation answers with the new row and what belongs to it")
def mutation(server):
    query = "mutation ($i: NEW!) { create_essays(input: $i) { id author { name } } }"
    query = query.replace("NEW", "essays_create_input" if server.name == "Quackapi" else "NewEssay")
    values = {"id": 9001, "author_id": 7, "title": "New", "words": 10}
    return graphql(server, query, {"i": values}) == {
        "data": {"create_essays": {"id": 9001, "author": {"name": "Author 7"}}}
    }


@check("GraphQL", "One part that fails is null with an error, and the others are answered")
def partial(server):
    selection = " { title }" if server.name == "Quackapi" else ""
    answer = graphql(server, "{ get_book(id: 999)" + selection + " authors(limit: 1) { id } }")
    error = answer["errors"][0]
    return answer["data"] == {"get_book": None, "authors": [{"id": 1}]} and error["message"] == "No book 999"


@check("GraphQL", "Tools can read the schema, and a page at /graphql tries queries")
def introspection(server):
    types = graphql(server, "{ __schema { types { name fields { name type { kind ofType { name } } } } } }")
    page = server.ask("GET", "/graphql", headers={"Accept": "text/html"})
    return len(types["data"]["__schema"]["types"]) > 10 and b"graphiql" in page.body.lower()


@check("GraphQL", "Any list can be filtered, sorted, paged and counted without code for it")
def filters(server):
    query = """{
      essays(where: {words: {gt: 200}, author: {name: {eq: "Author 2"}}}, order_by: [{words: desc}], limit: 2, offset: 1) { id }
      essays_aggregate(where: {id: {lte: 2000}}) { count avg { words } }
    }"""
    data = graphql(server, query)["data"]
    return data == {
        "essays": [{"id": 1801}, {"id": 1701}],
        "essays_aggregate": {"count": 2000, "avg": {"words": 1100.5}},
    }


@check("GraphQL", "Two writes in one mutation are undone together when the second fails")
def together(server):
    write = 'create_essays(input: {{id: {}, author_id: 1, title: "x", words: {}}}) {{ id }}'
    refused = graphql(server, "mutation { a: " + write.format(9100, 1) + " b: " + write.format(9101, -1) + " }")
    # The key is free again when the first write was undone.
    again = graphql(server, "mutation { " + write.format(9100, 1) + " }")
    return "errors" in refused and "errors" not in again


@check("GraphQL", "A query for more than 100,000 nested rows is refused without any setting")
def expensive(server):
    query = "{ authors { essays { author { essays { author { essays { id } } } } } } }"
    try:
        return "errors" in json.loads(server.ask("POST", "/graphql", json.dumps({"query": query}), JSON, 60).body)
    except OSError:
        return False


@check("Security", "An API key guards a route")
def api_key(server):
    refused = (
        server.ask("DELETE", "/books/2").status,
        server.ask("DELETE", "/books/2", headers={"X-API-Key": "x"}).status,
    )
    return refused == (401, 401) and server.ask("DELETE", "/books/2", headers=STAFF).status == 204


@check("Security", "Login against a salted password hash")
def login(server):
    good = server.ask("POST", "/login", "name=ann&password=correct+horse", FORM)
    bad = server.ask("POST", "/login", "name=ann&password=wrong", FORM)
    return good.json() == {"message": "welcome ann"} and (bad.status, bad.headers["WWW-Authenticate"]) == (401, "Basic")


@check("Security", "Cross-origin requests work for the listed site only")
def cors(server):
    ask = {"Access-Control-Request-Method": "GET"}
    good = server.ask("OPTIONS", "/books", headers=ask | {"Origin": "https://shop.example"})
    bad = server.ask("OPTIONS", "/books", headers=ask | {"Origin": "https://evil.example"})
    allow = "Access-Control-Allow-Origin"
    return good.headers[allow] == "https://shop.example" and bad.headers[allow] is None


@check("Security", "Another list of sites for one route")
def route_cors(server):
    answer = server.ask("GET", "/partner", headers={"Origin": "https://partner.example"})
    other = server.ask("GET", "/books/1", headers={"Origin": "https://partner.example"})
    allow = "Access-Control-Allow-Origin"
    return answer.headers[allow] == "https://partner.example" and other.headers[allow] is None


@check("Security", "User name and password in the browser's own window (HTTP Basic)")
def basic(server):
    def me(credentials):
        encoded = base64.b64encode(credentials.encode()).decode()
        return server.ask("GET", "/me", headers={"Authorization": f"Basic {encoded}"})

    nobody = server.ask("GET", "/me")
    return (
        (nobody.status, nobody.headers["WWW-Authenticate"].split()[0]) == (401, "Basic")
        and me("ann:wrong").status == 401
        and me("ann:correct horse").json() == {"name": "ann"}
    )


@check("Security", "The Authorize button of /docs signs in with a name and password")
def authorize(server):
    schemes = server.ask("GET", "/openapi.json").json()["components"]["securitySchemes"].values()
    flows = [scheme["flows"]["password"] for scheme in schemes if scheme["type"] == "oauth2"]
    form = "grant_type=password&username=ann&password=correct+horse"
    answer = server.ask("POST", "/" + flows[0]["tokenUrl"].lstrip("/"), form, FORM).json()
    signed_in = server.ask("GET", "/hello", headers={"Authorization": f"Bearer {answer['access_token']}"})
    return answer["token_type"] == "bearer" and signed_in.json() == {"message": "hello ann"}


@check("Security", "A route where signing in is optional")
def optional_login(server):
    wrong = server.ask("GET", "/hello", headers={"Authorization": "Bearer x"})
    return server.ask("GET", "/hello").json() == {"message": "hello stranger"} and wrong.status == 401


@check("Security", "Only the listed host names are answered")
def hosts(server):
    return server.ask("GET", "/books/1", headers={"Host": "evil.example"}).status == 400


@check("Security", "Headers against sniffing and framing, with one setting")
def security_headers(server):
    headers = server.ask("GET", "/page").headers
    return headers["X-Content-Type-Options"] == "nosniff" and headers["X-Frame-Options"] is not None


@check("Docs", "/docs, /redoc and an OpenAPI 3.1 document")
def docs(server):
    pages = [server.ask("GET", path).status for path in ("/docs", "/redoc")]
    return pages == [200, 200] and server.ask("GET", "/openapi.json").json()["openapi"].startswith("3.1")


@check("Docs", "The document describes the body, its limits and its allowed values")
def body_docs(server):
    document = server.ask("GET", "/openapi.json").json()
    schema = document["paths"]["/books"]["post"]["requestBody"]["content"]["application/json"]["schema"]
    schema = document["components"]["schemas"][schema["$ref"].split("/")[-1]] if "$ref" in schema else schema
    genre = schema["properties"]["genre"]
    genre = document["components"]["schemas"][genre["$ref"].split("/")[-1]] if "$ref" in genre else genre
    required = {"title", "isbn", "genre", "price"}
    return (
        genre["enum"] == ["fiction", "science", "poetry"]
        and schema["properties"]["isbn"]["pattern"] == "^[0-9]{13}$"
        and set(schema["required"]) == required
    )


@check("Running it", "Work after the answer (sign up now, send mail later)")
def background(server):
    answer = server.ask("POST", "/signup", "address=ann%40example.com", FORM)
    return (answer.status, answer.json()) == (202, {"queued": True})


@check("Running it", "Part of the API can stay in another running server")
def mounted(server):
    return server.ask("GET", "/old/books?page=2").body == b"old shop: /books?page=2"


@check("Running it", "Health check without writing one")
def health(server):
    return server.ask("GET", "/healthz").status == 200


@check("Running it", "60 clients on a query that never ends do not stop the others")
def busy(server):
    hanging = []
    for _ in range(60):
        connection = http.client.HTTPConnection("127.0.0.1", server.port)
        connection.request("GET", "/slow")
        hanging.append(connection)
    time.sleep(1)
    try:
        return server.ask("GET", "/books/1", timeout=5).status == 200
    except OSError:
        return False


@check("Running it", "A query that never ends is stopped after 30 seconds without any setting")
def runaway(server):
    try:
        return server.ask("GET", "/slow", timeout=40).status == 504
    except OSError:
        return False


class OldShop(http.server.BaseHTTPRequestHandler):
    """The other running server."""

    def do_GET(self):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(f"old shop: {self.path}".encode())

    def log_message(self, *_):
        pass


def run_checks(server):
    results = []
    for _, question, function in CHECKS:
        try:
            results.append(bool(function(server)))
        except Exception as error:  # A wrong shape is a wrong answer.
            print(f"{server.name}: {question}: {type(error).__name__}: {error}")
            results.append(False)
    return results


def resident_mib(server):
    status = Path(f"/proc/{server.process.pid}/status").read_text()
    return int(re.search(r"VmRSS:\s+(\d+)", status)[1]) / 1024


def graphql_speed(server, seconds=20):
    """Nested queries from 8 clients: median milliseconds, and queries a second."""
    query = "{ authors(limit: 20) { name essays(limit: 100) { id title words published author { name } } } }"
    body = json.dumps({"query": query})
    times = []
    end = time.monotonic() + seconds

    def client():
        connection = http.client.HTTPConnection("127.0.0.1", server.port, timeout=30)
        while time.monotonic() < end:
            started = time.monotonic()
            connection.request("POST", "/graphql", body, JSON)
            answer = json.loads(connection.getresponse().read())
            assert len(answer["data"]["authors"][0]["essays"]) == 20
            times.append((time.monotonic() - started) * 1000)

    threads = [threading.Thread(target=client) for _ in range(8)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    return statistics.median(times), len(times) / seconds


def soak(server, minutes):
    """Mixed requests from 16 clients. Returns requests, wrong answers, and memory at the first and last tenth."""
    end = time.monotonic() + minutes * 60
    counts, wrong, memory = Counter(), Counter(), []

    def client(number):
        connection = http.client.HTTPConnection("127.0.0.1", server.port, timeout=30)
        turn = number
        while time.monotonic() < end:
            turn += 1
            method, path, body, headers, expected = [
                ("GET", "/books/1", None, {}, 200),
                ("GET", "/books?genre=fiction&limit=5", None, {}, 200),
                ("GET", "/books/one", None, {}, 422),
                ("POST", "/books", json.dumps(BOOK | {"isbn": f"{number:03}{turn:010}"}), JSON, 201),
                ("POST", "/books", json.dumps(BOOK), JSON, 409),
                ("GET", "/export.csv?rows=5000", None, {}, 200),
                ("GET", "/files/a/b", None, {}, 200),
            ][turn % 7]
            try:
                connection.request(method, path, body, headers)
                response = connection.getresponse()
                response.read()
                status = response.status
            except (OSError, http.client.HTTPException) as error:
                connection.close()
                status = type(error).__name__
            counts["all"] += 1
            if status != expected:
                wrong[f"{method} {path.split('?')[0]}: {status}"] += 1

    server.ask("POST", "/books", json.dumps(BOOK), JSON)
    threads = [threading.Thread(target=client, args=(number,)) for number in range(16)]
    for thread in threads:
        thread.start()
    while any(thread.is_alive() for thread in threads):
        memory.append(resident_mib(server))
        time.sleep(1)
    tenth = max(1, len(memory) // 10)
    return counts["all"], dict(wrong), statistics.median(memory[:tenth]), statistics.median(memory[-tenth:])


def lines_of_code(name, comment):
    """Lines that are neither blank nor only a comment."""
    text = (HERE / name).read_text().splitlines()
    return sum(1 for line in text if line.strip() and not line.strip().startswith(comment))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("duckdb")
    parser.add_argument("extension")
    parser.add_argument("--minutes", type=float, default=0)
    parser.add_argument("--markdown", type=Path)
    arguments = parser.parse_args()

    starts = (quackapi, fastapi)
    results = {}

    def compare(start):
        server = start(arguments)
        try:
            results[server.name] = run_checks(server)
        finally:
            server.stop()

    old_shop = http.server.ThreadingHTTPServer(("127.0.0.1", OLD_SHOP_PORT), OldShop)
    threading.Thread(target=old_shop.serve_forever, daemon=True).start()

    # Side by side in time too: most of it is waiting for the query that never ends.
    threads = [threading.Thread(target=compare, args=(start,)) for start in starts]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()

    lines = ["| | Quackapi | FastAPI |", "|---|---|---|"]
    topic = None
    for index, (check_topic, question, _) in enumerate(CHECKS):
        if check_topic != topic:
            topic = check_topic
            lines.append(f"| **{topic}** | | |")
        mark = ["yes" if results[name][index] else "no" for name in ("Quackapi", "FastAPI")]
        lines.append(f"| {question} | {mark[0]} | {mark[1]} |")

    if arguments.minutes:
        measured = []
        for start in starts:
            startups = []
            for _ in range(10):
                server = start(arguments)
                startups.append(server.startup_ms)
                server.stop()
            server = start(arguments)
            idle = resident_mib(server)
            nested_ms, nested_rate = graphql_speed(server)
            requests, wrong, first, last = soak(server, arguments.minutes)
            stopping = time.monotonic()
            server.process.send_signal(signal.SIGTERM)
            server.process.wait()
            measured.append(
                (
                    statistics.median(startups),
                    idle,
                    requests,
                    wrong,
                    first,
                    last,
                    time.monotonic() - stopping,
                    nested_ms,
                    nested_rate,
                )
            )
        rows = list(zip(*measured))
        lines += ["", "| Measured | Quackapi | FastAPI |", "|---|---|---|"]
        lines.append("| Start to first answer, median of 10 | {:.0f} ms | {:.0f} ms |".format(*rows[0]))
        lines.append("| Memory when idle | {:.0f} MB | {:.0f} MB |".format(*rows[1]))
        lines.append(
            f"| Memory after the first tenth of {arguments.minutes:g} minutes, 16 clients | "
            + "{:.0f} MB | {:.0f} MB |".format(*rows[4])
        )
        lines.append("| Memory in the last tenth | {:.0f} MB | {:.0f} MB |".format(*rows[5]))
        lines.append("| Requests answered in that time | {:,} | {:,} |".format(*rows[2]))
        lines.append("| Wrong or missing answers | {} | {} |".format(*(sum(w.values()) for w in rows[3])))
        lines.append(
            "| A GraphQL query for 20 authors with 400 essays, 8 clients, median | {:.1f} ms | {:.1f} ms |".format(
                *rows[7]
            )
        )
        lines.append("| Such queries a second | {:,.0f} | {:,.0f} |".format(*rows[8]))
        print("Wrong answers:", *rows[3])
    lines.append("")
    lines.append(
        f"Lines of code: app.sql {lines_of_code('app.sql', '--')}, app.py {lines_of_code('app.py', '#')}, "
        f"shop_graphql.py {lines_of_code('shop_graphql.py', '#')}."
    )
    versions = ", ".join(
        f"{name} {version(name)}" for name in ("fastapi", "strawberry-graphql", "uvicorn", "pydantic", "duckdb")
    )
    lines.append(f"Run {datetime.now(timezone.utc):%Y-%m-%d}: {versions}, Python {sys.version.split()[0]}.")
    report = "\n".join(lines)
    print(report)
    if arguments.markdown:
        arguments.markdown.write_text(report + "\n")
    missing_answers = [check[1] for check, good in zip(CHECKS, results["Quackapi"]) if not good]
    if missing_answers:
        sys.exit(f"Quackapi fails: {missing_answers}")


if __name__ == "__main__":
    main()
