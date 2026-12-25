"""Requests that write the same row at the same time all take effect, or answer 409.

Usage: python test/python/test_write_conflicts.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import json
import re
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROUTES = """
CREATE TABLE counter (id INTEGER PRIMARY KEY, n INTEGER);
CREATE TABLE calls (n INTEGER);
INSERT INTO counter VALUES (1, 0);
CREATE ROUTE increment POST '/increment/:id' AS UPDATE counter SET n = n + 1 WHERE id = $id::INTEGER RETURNING n;
CREATE ROUTE upsert POST '/upsert/:id' AS
INSERT INTO counter VALUES ($id::INTEGER, 1) ON CONFLICT (id) DO UPDATE SET n = counter.n + 1 RETURNING n;
CREATE ROUTE plain_insert POST '/insert/:id' AS INSERT INTO counter VALUES ($id::INTEGER, 1) RETURNING n;
CREATE ROUTE calls_out POST '/calls-out' AS
UPDATE counter SET n = n + quackapi_selfdispatch('INSERT INTO calls VALUES (1)').status * 0 WHERE id = 1 RETURNING n;
CREATE TABLE history (n INTEGER);
CREATE ROUTE several POST '/several/:id' AS $$
  LET changed AS UPDATE counter SET n = n + 1 WHERE id = $id::INTEGER RETURNING n;
  INSERT INTO history SELECT n FROM changed;
  SELECT n FROM changed;
$$;
CREATE TABLE cells (id INTEGER PRIMARY KEY, owner VARCHAR, c0 INTEGER, c1 INTEGER, c2 INTEGER, c3 INTEGER, c4 INTEGER,
  c5 INTEGER, c6 INTEGER, c7 INTEGER);
INSERT INTO cells (id, owner) VALUES (1, 'ann');
CREATE TABLE guarded AS FROM cells;
CREATE UNIQUE INDEX guarded_id ON guarded (id);
CREATE TABLE owned AS FROM cells;
ALTER TABLE owned ADD PRIMARY KEY (id);
CREATE TABLE parents (id INTEGER PRIMARY KEY, owner VARCHAR, c0 INTEGER, c1 INTEGER, c2 INTEGER, c3 INTEGER, c4 INTEGER,
  c5 INTEGER, c6 INTEGER, c7 INTEGER);
INSERT INTO parents FROM cells;
CREATE TABLE children (parent INTEGER REFERENCES parents (id));
INSERT INTO children VALUES (1);
CREATE AUTH keys AS API_KEY;
FROM quackapi_add_api_key('keys', 'k', 'ann');
CREATE API FOR TABLE cells WRITABLE;
CREATE API FOR TABLE parents WRITABLE;
CREATE AUTH tokens AS JWT (SECRET 'at-least-32-random-bytes-go-here');
-- Each has something that was once taken for an effect outside the statement, or that failed to be planned again.
CREATE ROUTE typed_let POST '/count/typed-let' PARAM k INTEGER DEFAULT 1 AS $$
  LET changed AS UPDATE counter SET n = n + $k WHERE id = 1 RETURNING n; SELECT n FROM changed; $$;
CREATE ROUTE unnest_let POST '/count/unnest-let' PARAM ids INTEGER[] DEFAULT NULL AS $$
  LET wanted AS SELECT unnest($ids) AS id; UPDATE counter SET n = n + 1 WHERE id = 1 RETURNING n; $$;
CREATE ROUTE range_let POST '/count/range-let' PARAM k INTEGER DEFAULT 3 AS $$
  LET wanted AS SELECT r FROM range(1, $k) t(r); UPDATE counter SET n = n + 1 WHERE id = 1 RETURNING n; $$;
CREATE ROUTE unnest_from POST '/count/unnest-from' PARAM ids INTEGER[] DEFAULT NULL AS
UPDATE counter SET n = n + 1 FROM (SELECT count(*) FROM unnest($ids)) WHERE id = 1 RETURNING n;
CREATE ROUTE signs POST '/count/signs' AS $$
  LET changed AS UPDATE counter SET n = n + 1 WHERE id = 1 RETURNING n;
  SELECT n, quackapi_sign_token('tokens', '{"sub":"a"}', 60) AS token FROM changed; $$;
CREATE ROUTE verifies POST '/count/verifies' AS $$
  LET changed AS UPDATE counter SET n = n + 1 WHERE id = 1 RETURNING n;
  SELECT n, (quackapi_verify_auth('tokens', 'none')).ok AS ok FROM changed; $$;
CREATE TABLE numbered (id INTEGER PRIMARY KEY);
CREATE ROUTE next_number POST '/next-number' AS
INSERT INTO numbered SELECT coalesce(max(id), 0) + 1 FROM numbered RETURNING id;
CREATE ROUTE taken POST '/taken' AS INSERT INTO numbered VALUES (0), (0) RETURNING id;
CREATE ROUTE keyed POST '/count/keyed' IDEMPOTENT (shared_keys = true) AS
UPDATE counter SET n = n + 1 WHERE id = 1 RETURNING n;
CREATE ROUTE keyed_script POST '/count/keyed-script' IDEMPOTENT (shared_keys = true) AS $$
  LET changed AS UPDATE counter SET n = n + 1 WHERE id = 1 RETURNING n; SELECT n FROM changed; $$;
CREATE TABLE seen (id INTEGER PRIMARY KEY);
CREATE ROUTE keyed_once POST '/once/:id' IDEMPOTENT (shared_keys = true) AS
INSERT OR IGNORE INTO seen VALUES ($id::INTEGER) RETURNING id;
CREATE ROUTE keyed_calls_out POST '/keyed-calls-out' IDEMPOTENT (shared_keys = true) AS
UPDATE counter SET n = n + quackapi_selfdispatch('INSERT INTO calls VALUES (1)').status * 0 WHERE id = 1 RETURNING n;
CREATE GRAPHQL ROUTE gql POST '/gql' FROM cells WRITABLE, parents WRITABLE, owned WRITABLE REQUIRE keys;
"""

GUIDE = (Path(__file__).parents[2] / "docs/guide/routes-and-params.md").read_text()
CONFLICT = {"detail": "Another request was writing the same data at the same time. Send this request again"}

# Last, because a policy on any table stops ordinary routes from writing.
GUARDED = """
CREATE API FOR TABLE guarded WRITABLE REQUIRE keys;
CREATE ROW ACCESS POLICY own AS (owner VARCHAR) RETURNS BOOLEAN USING (owner = $claims_sub);
ALTER TABLE guarded ADD ROW ACCESS POLICY own ON (owner);
ALTER TABLE owned ADD ROW ACCESS POLICY own ON (owner);
"""


class Shell:
    """A DuckDB shell that serves the routes and can hold a transaction of its own open."""

    def __init__(self, binary, setup):
        self.process = subprocess.Popen(
            [binary, "-unsigned", "-csv", "-noheader"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        self.run(setup)

    def run(self, sql):
        """Run the statements and return the lines they printed."""
        self.process.stdin.write(sql + "\n.print --done--\n")
        self.process.stdin.flush()
        lines = []
        while True:
            line = self.process.stdout.readline()
            if not line:
                raise RuntimeError("The DuckDB shell ended early")
            if line.strip() == "--done--":
                return lines
            lines.append(line.strip())

    def close(self):
        self.process.stdin.close()
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def post(port, path):
    return send(port, "POST", path, b"")


def guide_example(route):
    """The SQL block of the guide that creates `route`."""
    return next(block for block in re.findall(r"```sql\n(.*?)```", GUIDE, re.S) if f"CREATE ROUTE {route} " in block)


def send(port, method, path, data):
    return exchange(port, method, path, data, {})[:2]


def exchange(port, method, path, data, headers):
    # No proxy: the server is on this machine.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data, method=method, headers=headers)
    if data:
        request.add_header("Content-Type", "application/json")
        request.add_header("X-API-Key", "k")
    try:
        with opener.open(request, timeout=30) as response:
            return response.status, json.loads(response.read()), response.headers
    except urllib.error.HTTPError as error:
        return error.code, json.loads(error.read()), error.headers


def keyed(port, path, key):
    return exchange(port, "POST", path, b"", {"Idempotency-Key": str(key)})


def check_counting(shell, port):
    """Handlers that are safe to run again, also with an idempotency key."""
    # Fewer clients than elsewhere: with a key more of the work is in the transaction, and none may run out of time.
    pool = ThreadPoolExecutor(4)
    for name in ("typed-let", "unnest-let", "range-let", "unnest-from", "signs", "verifies", "keyed", "keyed-script"):
        shell.run("UPDATE counter SET n = 0 WHERE id = 1 RETURNING n;")
        answers = list(pool.map(lambda key: keyed(port, f"/count/{name}", key), range(96)))
        assert {answer[0] for answer in answers} == {200}, (name, [a[:2] for a in answers if a[0] != 200][:3])
        assert sorted(body[0]["n"] for _, body, _ in answers) == list(range(1, 97)), name
    # A key that was used gives the first answer, and counts nothing.
    status, body, headers = keyed(port, "/count/keyed", 0)
    assert status == 200 and headers["Idempotent-Replayed"] == "true" and body in [a[1] for a in answers], body
    assert shell.run("SELECT n FROM counter WHERE id = 1;") == ["96"]
    # Each looks for a free number, and another request may take it first. A real duplicate stays a 409.
    numbers = list(pool.map(lambda key: keyed(port, "/next-number", key), range(64)))
    assert sorted((status, body[0]["id"]) for status, body, _ in numbers) == [(200, n) for n in range(1, 65)], numbers
    assert keyed(port, "/taken", 0)[0] == 409
    # The conflict comes with the commit here.
    for row in range(20):
        answers = list(pool.map(lambda key: keyed(port, f"/once/{row}", f"{row}-{key}")[:2], range(8)))
        assert sorted(answers, key=str) == [(200, [])] * 7 + [(200, [{"id": row}])], answers


def check_guide(shell, pool, port):
    """The examples of the guide under the load that they are written for."""
    shell.run(guide_example("place_order"))
    shell.run("CREATE ROUTE restock POST '/restock' AS UPDATE stock SET in_stock = in_stock + 1 RETURNING in_stock;")
    shell.run("UPDATE stock SET in_stock = 100000 WHERE item = 'pen' RETURNING item;")
    order = b'{"customer": "ada", "lines": [{"item": "pen", "qty": 2}]}'
    statuses = list(pool.map(lambda _: send(port, "POST", "/orders", order)[0], range(100)))
    assert statuses == [201] * 100, statuses
    # Next to another route that updates the row. Fewer clients, as a short handler wins most conflicts with a long one.
    calls = [("/orders", order), ("/restock", b"")] * 50
    statuses = list(ThreadPoolExecutor(4).map(lambda call: send(port, "POST", *call)[0], calls))
    assert statuses == [201, 200] * 50, statuses
    assert shell.run("SELECT in_stock FROM stock WHERE item = 'pen';") == ["99750"]
    assert shell.run("SELECT (SELECT count(*) FROM orders), (SELECT sum(qty) FROM order_lines);") == ["150,300"]

    shell.run(guide_example("step_down"))
    for _ in range(40):
        shell.run("UPDATE members SET role = 'owner';")
        statuses = sorted(pool.map(lambda name: post(port, f"/teams/1/members/{name}/step-down")[0], ("ada", "bob")))
        assert statuses == [200, 409], statuses
        assert shell.run("SELECT count(*) FROM members WHERE role = 'owner';") == ["1"]


def check_table(shell, pool, port, table):
    def count(column):
        return {send(port, "PATCH", f"/{table}/1", json.dumps({f"c{column}": n}).encode())[0] for n in range(1, 26)}

    assert set().union(*pool.map(count, range(8))) == {200}
    columns = ", ".join(f"c{column}" for column in range(8))
    assert shell.run(f"SELECT {columns} FROM {table};") == [",".join(["25"] * 8)]
    # One of the requests that create the same key wins.
    row = b'{"id": 2, "owner": "ann"}'
    statuses = sorted(pool.map(lambda _: send(port, "POST", f"/{table}", row)[0], range(16)))
    assert statuses == [201] + [409] * 15, statuses


def check_graphql(shell, pool, port, table):
    """Mutations of one row, each with two writes that count or fail together."""

    def mutate(text):
        status, body = send(port, "POST", "/gql", json.dumps({"query": "mutation {" + text + "}"}).encode())
        assert status == 200, (status, body)
        return body

    def count(column):
        for n in range(26, 46):
            answer = mutate(
                f"a: update_{table}(id: 1, input: {{c{column}: {-n}}}) {{ id }}"
                f"b: update_{table}(id: 1, input: {{c{column}: {n}}}) {{ c{column} }}"
            )
            assert answer == {"data": {"a": {"id": 1}, "b": {f"c{column}": n}}}, answer

    list(pool.map(count, range(8)))
    columns = ", ".join(f"c{column}" for column in range(8))
    assert shell.run(f"SELECT {columns} FROM {table} WHERE id = 1;") == [",".join(["45"] * 8)]
    # Of the mutations that create the same key one wins, and the others leave nothing behind.
    answers = list(
        pool.map(
            lambda n: mutate(
                f'a: create_{table}(input: {{id: {100 + n}, owner: "ann"}}) {{ id }}'
                f'b: create_{table}(input: {{id: 99, owner: "ann"}}) {{ id }}'
            ),
            range(16),
        )
    )
    codes = [answer["errors"][0]["extensions"]["code"] for answer in answers if "errors" in answer]
    assert codes == ["CONFLICT"] * 15, answers
    assert shell.run(f"SELECT count(*) FROM {table} WHERE id >= 99;") == ["2"]


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def check(binary, extension, handler_cache):
    port = free_port()
    shell = Shell(
        binary,
        f"LOAD '{extension}';{ROUTES}"
        f"FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', handler_cache := {handler_cache});"
        f"FROM quackapi_wait({port}, 10000);",
    )
    try:
        with ThreadPoolExecutor(16) as pool:
            for path, row in (("/increment/1", 1), ("/upsert/2", 2)):
                answers = list(pool.map(lambda _: post(port, path), range(400)))
                assert {status for status, _ in answers} == {200}, [a for a in answers if a[0] != 200][:3]
                # Each request saw its own increment, so none was lost or applied twice.
                assert sorted(body[0]["n"] for _, body in answers) == list(range(1, 401))
                assert shell.run(f"SELECT n FROM counter WHERE id = {row};") == ["400"]

            # Several statements are run again together: one line of history for each increment.
            answers = list(pool.map(lambda _: post(port, "/several/1"), range(400)))
            assert {status for status, _ in answers} == {200}, [a for a in answers if a[0] != 200][:3]
            assert sorted(body[0]["n"] for _, body in answers) == list(range(401, 801))
            assert shell.run("SELECT count(*), count(DISTINCT n), min(n), max(n) FROM history;") == ["400,400,401,800"]

            # The first upserts of a key race to insert it.
            for key in range(100, 130):
                answers = list(pool.map(lambda _: post(port, f"/upsert/{key}"), range(16)))
                assert {status for status, _ in answers} == {200}, [a for a in answers if a[0] != 200][:3]

            # Updates of one row through a generated API, each worker counting in a column of its own.
            check_table(shell, pool, port, "cells")
            check_graphql(shell, pool, port, "cells")

            check_counting(shell, port)
            check_guide(shell, pool, port)

            # A plain duplicate is the client's to resolve, and is not tried again.
            assert post(port, "/insert/1")[0] == 409

            # RETURNING on the held update makes DuckDB rewrite the row, as the routes' own updates do. DuckDB does not
            # see a conflict between a rewrite and an in-place update of a table with a primary key.
            # A request waits for a transaction that holds its row, and then applies to what that one wrote.
            shell.run("BEGIN; UPDATE counter SET n = 1000 WHERE id = 1 RETURNING n;")
            waiting = pool.submit(post, port, "/increment/1")
            time.sleep(0.5)
            assert not waiting.done(), waiting.result()
            shell.run("COMMIT;")
            assert waiting.result() == (200, [{"n": 1001}])

            # It does not wait forever.
            shell.run("BEGIN; UPDATE counter SET n = 0 WHERE id = 1 RETURNING n;")
            for path in ("/increment/1", "/count/keyed"):
                started = time.monotonic()
                status, body, headers = keyed(port, path, "held")
                assert (status, body, headers["Retry-After"]) == (409, CONFLICT, "1"), (status, body)
                assert 4 < time.monotonic() - started < 15

            # A handler that calls out is not run a second time: the rollback cannot undo the call.
            assert post(port, "/calls-out") == (409, CONFLICT)
            assert keyed(port, "/keyed-calls-out", "held")[:2] == (409, CONFLICT)
            shell.run("ROLLBACK;")
            assert shell.run("SELECT sum(n) FROM calls;") == ["2"]
            # The key of a request that failed is free.
            assert keyed(port, "/count/keyed", "held")[:2] == (200, [{"n": 1002}])
            shell.run("UPDATE counter SET n = 1001 WHERE id = 1 RETURNING n;")
            assert post(port, "/calls-out") == (200, [{"n": 1001}])

            # The check of a row access policy is part of the statement that is run again.
            shell.run(GUARDED)
            check_table(shell, pool, port, "guarded")
            check_graphql(shell, pool, port, "owned")
            # An update of a row that a foreign key refers to is two statements, and both are run again.
            check_table(shell, pool, port, "parents")
            check_graphql(shell, pool, port, "parents")
        print(
            f"Write conflicts, handler_cache {handler_cache}: concurrent updates, upserts, keyed requests, the guide's examples, table API writes and GraphQL mutations all applied; a held row and a calling handler gave 409"
        )
    finally:
        shell.close()


def main():
    binary, extension = sys.argv[1:]
    extension = str(Path(extension).resolve()).replace("'", "''")
    # The handler cache runs a repeat request's statement on a path of its own.
    for handler_cache in ("true", "false"):
        check(binary, extension, handler_cache)


if __name__ == "__main__":
    main()
