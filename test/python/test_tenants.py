"""Check TENANT_CLAIM: each token's requests stay in its own tenant's database.

Every way a request reaches a database is tried with two tenants whose tables have the same names and other contents:
routes, streams, WebSockets, GraphQL, table APIs, nested queries, row policies and remembered handlers.

Usage: uv run --with cryptography --with pyarrow python test/python/test_tenants.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pyarrow as pa
import test_identity_provider as idp
from test_identity_provider import SECRET, WebSocket, bearer, check, claims, failures, hs256, request

PORT = 29383
REFUSED = '{"detail":"No database for this account"}'


def person(tenant, **more):
    return hs256(SECRET, claims(iss="app", aud=None, org=tenant, **more))


ACME, GLOBEX, INITECH = person("acme"), person("globex"), person("Initech")

SCHEMA = f"""
CREATE AUTH staff AS JWT (SECRET '{SECRET}', ISSUER 'app', COOKIE 'sid', TENANT_CLAIM 'org');
CREATE AUTH plain AS JWT (SECRET '{SECRET}', ISSUER 'app');
CREATE TABLE orders AS SELECT 0 AS id, 'shared-leak' AS item, 0 AS qty;
CREATE TABLE notes AS SELECT 'shared-leak' AS note;
CREATE TABLE seen (who VARCHAR);
ATTACH ':memory:' AS shared;
CREATE TABLE shared.products AS SELECT 'anvil' AS name;
CREATE SCHEMA _quackapi;
CREATE TABLE _quackapi.definitions AS SELECT 'globex-secret' AS definition;
"""

ROUTES = """
CREATE ROUTE orders GET '/orders' REQUIRE staff AS SELECT id, item, qty FROM orders ORDER BY id;
CREATE ROUTE main_orders GET '/main-orders' REQUIRE staff AS SELECT item FROM main.orders ORDER BY id;
CREATE ROUTE one GET '/orders/:id' REQUIRE staff AS SELECT id, item FROM orders WHERE id = $id;
CREATE ROUTE by_qty GET '/by-qty' REQUIRE staff AS SELECT item FROM orders WHERE qty = $qty;
CREATE ROUTE notes GET '/notes' REQUIRE staff AS SELECT note FROM notes;
CREATE ROUTE add_order POST '/orders' REQUIRE staff AS
INSERT INTO orders (id, item) VALUES ($id, $item) RETURNING id, item;
CREATE ROUTE where_am_i GET '/where' REQUIRE staff AS SELECT current_database() AS db, $claims_org AS org;
CREATE ROUTE products GET '/products' REQUIRE staff AS SELECT name FROM shared.products;
CREATE ROUTE shared_orders GET '/shared-orders' REQUIRE staff AS SELECT item FROM memory.main.orders;
CREATE ROUTE rooms GET '/rooms' REQUIRE staff AS SELECT * FROM rooms;
CREATE ROUTE lines GET '/lines' REQUIRE staff FORMAT ndjson WITH (stream := true) AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE json_lines GET '/json-lines' REQUIRE staff WITH (stream := true) AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE pages GET '/pages' REQUIRE staff PAGINATE BY id LIMIT 5 AS SELECT id, item FROM orders;
CREATE ROUTE cached GET '/cached' REQUIRE staff CACHE AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE cached_hour GET '/cached-hour' REQUIRE staff CACHE TTL '1h' AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE table_lines GET '/x/lines' REQUIRE staff FORMAT csv WITH (stream := true) AS SELECT * FROM query_table($name);
CREATE ROUTE arrow GET '/arrow' REQUIRE staff FORMAT arrow AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE arrow_lines GET '/arrow/lines' REQUIRE staff FORMAT arrow WITH (stream := true) AS
SELECT item FROM orders ORDER BY id;
CREATE ROUTE arrow_match POST '/arrow/match' REQUIRE staff FORMAT arrow BODY ARROW (id INTEGER) WITH (stream := true) AS
SELECT item FROM orders JOIN quackapi_body() USING (id) ORDER BY id;
CREATE ROUTE arrow_any POST '/arrow/any' REQUIRE staff BODY ARROW AS
SELECT item FROM orders JOIN quackapi_body() USING (id) ORDER BY id;
CREATE ROUTE arrow_load POST '/arrow/load' REQUIRE staff BODY ARROW (id INTEGER, item VARCHAR) AS
INSERT INTO orders (id, item) SELECT id, item FROM quackapi_body();
CREATE ROUTE arrow_named POST '/x/arrow' REQUIRE staff BODY ARROW (id INTEGER) AS
SELECT item FROM tenant_globex.orders JOIN quackapi_body() USING (id);
CREATE ROUTE arrow_named_any POST '/x/arrow-any' REQUIRE staff BODY ARROW AS
INSERT INTO tenant_globex.orders (id, item) SELECT id, 'stolen' FROM quackapi_body();
CREATE ROUTE tool GET '/tool' MCP TOOL 'The names of the rooms' REQUIRE staff AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE qty_typed POST '/typed' REQUIRE staff BODY TYPE '{"item":"VARCHAR"}' AS
SELECT ($body).item AS said, (SELECT min(item) FROM orders) AS item;

CREATE ROUTE named GET '/x/named' REQUIRE staff AS SELECT item FROM tenant_globex.orders;
CREATE ROUTE named_case GET '/x/case' REQUIRE staff AS SELECT item FROM "TENANT_Globex".main.orders;
CREATE ROUTE named_join GET '/x/join' REQUIRE staff AS
SELECT o.item FROM orders o WHERE EXISTS (SELECT 1 FROM tenant_globex.orders g WHERE g.id = o.id);
CREATE ROUTE named_view GET '/x/view' REQUIRE staff AS SELECT item FROM shared.globex_orders;
CREATE ROUTE named_macro GET '/x/macro' REQUIRE staff AS SELECT * FROM shared.globex_macro();
CREATE ROUTE named_table GET '/x/table' REQUIRE staff AS SELECT * FROM query_table($name);
CREATE ROUTE table_values GET '/x/values' REQUIRE staff AS SELECT stats FROM pragma_storage_info($name);
CREATE ROUTE table_sample GET '/x/sample' REQUIRE staff AS SELECT s::VARCHAR AS row FROM duckdb_table_sample($name) s;
CREATE ROUTE all_jobs GET '/x/jobs' REQUIRE staff AS SELECT job_id FROM quackapi_async_jobs();
CREATE ROUTE named_with GET '/x/cte' REQUIRE staff AS WITH w AS (SELECT 1 AS mine) SELECT * FROM query_table('w');
CREATE ROUTE named_query GET '/x/query' REQUIRE staff AS SELECT * FROM query($name);
CREATE ROUTE named_lookup GET '/x/lookup/:id' REQUIRE staff AS SELECT item FROM tenant_globex.orders WHERE id = $id;
CREATE ROUTE named_insert POST '/x/insert' REQUIRE staff AS
INSERT INTO tenant_globex.orders (id, item) VALUES (99, 'planted') RETURNING id;
CREATE ROUTE named_update POST '/x/update' REQUIRE staff AS
UPDATE tenant_globex.orders SET item = 'planted' RETURNING id;
CREATE ROUTE named_delete POST '/x/delete' REQUIRE staff AS DELETE FROM tenant_globex.orders RETURNING id;
CREATE ROUTE named_sequence GET '/x/sequence' REQUIRE staff AS SELECT nextval('tenant_globex.numbers') AS n;
CREATE ROUTE named_nested GET '/x/nested' REQUIRE staff AS
SELECT quackapi_selfdispatch('SELECT item FROM tenant_globex.orders') AS answer;
CREATE ROUTE named_use GET '/x/use' REQUIRE staff AS
SELECT quackapi_selfdispatch('USE tenant_globex; SELECT item FROM orders') AS answer;

CREATE ROUTE nested GET '/nested' REQUIRE staff AS
SELECT quackapi_selfdispatch('SELECT item FROM orders ORDER BY id LIMIT 1') AS answer;
CREATE ROUTE admin GET '/admin' REQUIRE plain AS SELECT item FROM tenant_globex.orders ORDER BY id;
CREATE ROUTE public GET '/public' AS SELECT item FROM orders;
CREATE GROUP team WITH (prefix='/team', auth=staff);
CREATE ROUTE grouped GET '/orders' GROUP team AS SELECT item FROM orders ORDER BY id;

CREATE ROUTE report GET '/report' REQUIRE staff ASYNC AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE report_named GET '/x/report' REQUIRE staff ASYNC AS SELECT * FROM query_table($name);
CREATE ROUTE once POST '/once' REQUIRE staff IDEMPOTENT AS
INSERT INTO rooms (room_label) VALUES ($label) RETURNING room_label, current_database() AS db;
CREATE ROUTE once_read POST '/once-read' REQUIRE staff IDEMPOTENT AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE once_later POST '/once-later' REQUIRE staff IDEMPOTENT ASYNC AS
INSERT INTO rooms (room_label) VALUES ($label) RETURNING room_label;
CREATE ROUTE count_rooms GET '/count-rooms' REQUIRE staff AS SELECT room_label AS item FROM rooms ORDER BY 1;

CREATE STREAM events GET '/events' REQUIRE staff AS SELECT item FROM orders ORDER BY id;
CREATE STREAM ticks GET '/ticks' REQUIRE staff WITH (interval='300ms') AS SELECT item FROM orders ORDER BY id LIMIT 1;
CREATE STREAM events_named GET '/x/events' REQUIRE staff AS SELECT item FROM tenant_globex.orders;
CREATE STREAM ws WS '/ws' REQUIRE staff AS SELECT item FROM orders WHERE id::VARCHAR = $message;
CREATE STREAM ws_named WS '/x/ws' REQUIRE staff AS SELECT item FROM tenant_globex.orders;
CREATE GRAPHQL ROUTE gql POST '/gql' FROM orders WRITABLE, ROUTE one REQUIRE staff;
CREATE API FOR TABLE orders AT '/api/orders' WRITABLE REQUIRE staff;
CREATE API FOR TABLE notes AT '/notes' KEY 'note' GROUP team;

CREATE MIDDLEWARE seen BEFORE AS INSERT INTO seen VALUES ($auth_subject) RETURNING true AS allow;
CREATE ROUTE seen GET '/seen' AS SELECT count(*) AS n FROM seen;
CREATE ROUTE auths GET '/auths' AS SELECT name, tenant_claim FROM quackapi_auths() ORDER BY name;
"""

# Statements that must fail, with a part of the message.
MISTAKES = [
    ("CREATE ROUTE late GET '/late' REQUIRE staff AS SELECT * FROM products;", "products"),
    ("CREATE ROUTE any_sql POST '/any-sql' REQUIRE staff AS $sql;", "runs its caller's SQL"),
    ("CREATE ROUTE late GET '/late' REQUIRE staff AS SELECT * FROM tenant_globex.orders;", "another tenant"),
    ("CREATE STREAM late GET '/late-events' REQUIRE staff AS SELECT * FROM products;", "products"),
]


def answers(path, token, **more):
    status, _, body = bearer(path, token, **more)
    return status, json.loads(body) if status == 200 else body


def items(path, token, **more):
    status, body = answers(path, token, **more)
    return [row["item"] for row in body] if status == 200 else (status, body)


def post(path, token, body):
    return request(path, "POST", json.dumps(body), Authorization=f"Bearer {token}", Content_Type="application/json")


ARROW = "application/vnd.apache.arrow.stream"


def arrow(path, token, table=None):
    """Send a table, or nothing, and read an Arrow or JSON answer. Returns the status and the items or the body."""
    headers = {"Authorization": f"Bearer {token}"}
    body = None
    if table is not None:
        sink = pa.BufferOutputStream()
        with pa.ipc.new_stream(sink, table.schema) as writer:
            writer.write_table(table)
        body = sink.getvalue().to_pybytes()
        headers["Content-Type"] = ARROW
    connection = idp.http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    connection.request("GET" if table is None else "POST", path, body, headers)
    response = connection.getresponse()
    body = response.read()
    connection.close()
    if response.getheader("Content-Type") == ARROW:
        return response.status, pa.ipc.open_stream(body).read_all()["item"].to_pylist()
    return response.status, body.decode()


def check_own_database():
    for name, token, mine in (
        ("acme", ACME, ["acme-1", "acme-2"]),
        ("globex", GLOBEX, ["globex-1", "globex-2"]),
        ("Initech", INITECH, ["initech-1"]),
    ):
        # Twice, so that the second answer comes from a remembered handler.
        for attempt in ("first", "second"):
            for path in ("/orders", "/main-orders", "/team/orders", "/api/orders", "/json-lines", "/pages"):
                got = items(path, token)
                check(got == mine, f"{name}, {attempt} request: {path} has only its own rows ({got})")
            for path in ("/cached", "/cached-hour"):
                _, headers, body = bearer(path, token)
                check(
                    [row["item"] for row in json.loads(body)] == mine
                    and headers["x-cache"] == ("MISS" if attempt == "first" else "HIT"),
                    f"{name}, {attempt} request: {path} keeps its own answer ({headers.get('x-cache')} {body})",
                )
            got = items("/orders/1", token) or answers("/orders/1", token)
            check(got == mine[:1], f"{name}, {attempt} request: one row by key ({got})")
            check(answers("/where", token)[1] == [{"db": f"tenant_{name}", "org": name}], f"{name}: current database")
            check(answers("/products", token)[1] == [{"name": "anvil"}], f"{name}: a shared table, named in full")
            status, _, body = post("/typed", token, {"item": "hi"})
            check(
                status == 200 and json.loads(body) == [{"said": "hi", "item": mine[0]}], f"{name}: typed body ({body})"
            )
            body = bearer("/nested", token)[2]
            others = {"acme-", "globex-", "initech-", "leak"} - {f"{name.lower()}-"}
            check(mine[0] in body and not any(other in body for other in others), f"{name}: a nested query ({body})")
            body = bearer("/events", token)[2]
            check(body.count("data:") == len(mine) and all(item in body for item in mine), f"{name}: events ({body!r})")
            body = bearer("/lines", token)[2]
            check(
                [json.loads(line)["item"] for line in body.splitlines()] == mine,
                f"{name}: a streamed answer ({body!r})",
            )
            for path in ("/arrow", "/arrow/lines"):
                got = arrow(path, token)
                check(got == (200, mine), f"{name}: Arrow from {path} ({got})")
            wanted = pa.table({"id": pa.array([1, 2, 3], pa.int32())})
            got = arrow("/arrow/match", token, wanted)
            check(got == (200, mine), f"{name}: an Arrow body joined and streamed back ({got})")
            status, body = arrow("/arrow/any", token, wanted)
            check(
                status == 200 and [row["item"] for row in json.loads(body)] == mine, f"{name}: an Arrow body ({body})"
            )
            call = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool", "arguments": {}}}
            body = post("/mcp", token, call)[2]
            check(mine[0] in body and not any(other in body for other in others), f"{name}: an MCP tool ({body})")
            status, _, body = post("/gql", token, {"query": "{ orders { item } }"})
            got = [row["item"] for row in json.loads(body).get("data", {}).get("orders", [])]
            check(sorted(got) == mine, f"{name}: GraphQL ({body})")
        client = WebSocket("/ws", Authorization=f"Bearer {token}")
        client.socket.sendall(b"\x81\x81\0\0\0\0" + b"1")
        got = client.frame()
        check(got == (1, json.dumps({"item": mine[0]}, separators=(",", ":"))), f"{name}: WebSocket ({got})")
        client.close()
    # The same text, but qty is a number for acme and text for globex.
    for _ in range(2):
        check(items("/by-qty?qty=7", ACME) == ["acme-1"], "a remembered handler keeps acme's column types")
        check(items("/by-qty?qty=seven", GLOBEX) == ["globex-1"], "a remembered handler keeps globex's column types")
    check(bearer("/by-qty?qty=seven", ACME)[0] == 422, "acme's number is still checked as a number")
    check(
        items("/orders", ACME, Cookie=f"sid={GLOBEX}") == ["acme-1", "acme-2"], "the header's token wins over a cookie"
    )
    got = request("/orders", Cookie=f"sid={GLOBEX}")[2]
    check("globex-1" in got and "acme" not in got, "a session cookie works in its own tenant")


def graphql(token, query):
    return json.loads(post("/gql", token, {"query": query})[2])


def check_graphql():
    """Each tenant has a schema of its own, also right after another tenant's was made."""
    kind = '{ __type(name: "orders") { fields { name type { name } } } }'
    for _ in range(2):
        for name, token, scalar, seven in (("acme", ACME, "Int", 7), ("globex", GLOBEX, "String", "seven")):
            fields = graphql(token, kind)["data"]["__type"]["fields"]
            types = {field["name"]: field["type"]["name"] for field in fields}
            check(types["qty"] == scalar, f"{name}: GraphQL has its column types ({types})")
            sdl = bearer("/gql/schema.graphql", token)[2]
            check(f"  qty: {scalar}\n" in sdl, f"{name}: the schema as text has them too")
            got = graphql(token, f"{{ orders(where: {{qty: {{eq: {json.dumps(seven)}}}}}) {{ item qty }} }}")
            check(got == {"data": {"orders": [{"item": f"{name}-1", "qty": seven}]}}, f"{name}: a filter ({got})")
            got = graphql(token, "{ one(id: 1) { item } }")
            check(got == {"data": {"one": [{"item": f"{name}-1"}]}}, f"{name}: a route as a field ({got})")
    got = graphql(ACME, "{ orders(where: {qty: {eq: \"seven\"}}) { item } }")
    check("errors" in got, f"globex's schema is not used for acme ({got})")
    got = graphql(ACME, 'mutation { create_orders(input: {id: 50, item: "from-graphql"}) { item } }')
    check(got == {"data": {"create_orders": {"item": "from-graphql"}}}, f"acme: a mutation ({got})")
    seen = "{ orders_by_id(id: 50) { item } }"
    check(graphql(GLOBEX, seen) == {"data": {"orders_by_id": None}}, "acme's mutation is not in globex")
    for query in (
        "mutation { update_orders(id: 50, input: {item: \"x\"}) { id } }",
        "mutation { delete_orders(id: 50) { id } }",
    ):
        got = graphql(GLOBEX, query)
        check(list(got["data"].values()) == [None], f"globex cannot change acme's row ({got})")
    got = graphql(ACME, "mutation { delete_orders(id: 50) { item } }")
    check(got == {"data": {"delete_orders": {"item": "from-graphql"}}}, f"acme: its row is still there ({got})")


def check_no_fallback():
    # globex has no `notes`, but the shared database and acme do.
    check(answers("/notes", ACME) == (200, [{"note": "acme-note"}]), "acme has notes")
    for path in ("/notes", "/team/notes"):
        status, _, body = bearer(path, GLOBEX)
        check(
            status >= 400 and "leak" not in body and "acme" not in body,
            f"{path}: nobody else's notes ({status} {body})",
        )


def check_refusals():
    gone = person("globex", exp=int(time.time()) - 5)
    for what, token in (
        ("an unknown tenant", person("umbrella")),
        ("no claim", person(None)),
        ("an empty claim", person("")),
        ("another case", person("ACME")),
        ("another case of a name with capitals", person("initech")),
        ("the prefix in the claim", person("tenant_acme")),
        ("the shared database", person("memory")),
        ("a system database", person("system")),
        ("a quoted name", person('acme"; DROP TABLE orders; --')),
        ("a dotted name", person("acme.main")),
        ("a path", person("../globex")),
        ("a newline", person("acme\n")),
        ("a zero byte", person("acme\0")),
        ("a long name", person("a" * 65)),
        ("a list", person(["acme", "globex"])),
        ("an object", person({"id": "acme"})),
        ("a Postgres or other database", person("other")),
    ):
        for path in ("/orders", "/api/orders", "/events"):
            status, _, body = bearer(path, token)
            check((status, body) == (403, REFUSED), f"{what}: {path} ({status} {body!r})")
        check(post("/gql", token, {"query": "{ orders { item } }"})[0] == 403, f"{what}: GraphQL")
        client = WebSocket("/ws", Authorization=f"Bearer {token}")
        check(client.status == 403, f"{what}: WebSocket ({client.status})")
        client.close()
    check(bearer("/orders", gone)[0] == 401, "an expired token")
    check(request("/orders")[0] == 401, "no token")
    forged = hs256("another-secret-of-at-least-32-bytes!", claims(iss="app", aud=None, org="globex"))
    check(bearer("/orders", forged)[0] == 401, "a forged token")


def check_naming():
    """Nothing but the token chooses the tenant."""
    for query in ("org=globex", "claims_org=globex", "tenant=globex", "db=tenant_globex", "$claims_org=globex"):
        got = items(f"/orders?{query}", ACME)
        check(got == ["acme-1", "acme-2"], f"a query parameter does not choose the tenant: {query} ({got})")
    for name in ("Org", "X_Tenant", "X_Tenant_Id", "Claims_Org", "X_Database"):
        got = items("/orders", ACME, **{name: "globex"})
        check(got == ["acme-1", "acme-2"], f"a header does not choose the tenant: {name} ({got})")
    body = post("/typed", ACME, {"item": "x", "org": "globex", "claims_org": "globex"})[2]
    check("globex" not in body, f"a body does not choose the tenant ({body})")

    before = items("/orders", GLOBEX)
    for attempt in ("first", "second"):
        for path in ("named", "case", "join", "view", "macro", "lookup/1", "sequence", "nested", "use", "events"):
            status, _, body = bearer(f"/x/{path}", ACME)
            refused = status >= 400 or path in ("nested", "use")
            check(
                refused and "globex-" not in body, f"{attempt}: SQL that names globex: {path} ({status} {body[:90]!r})"
            )
        for name in ("tenant_globex.orders", "TENANT_GLOBEX.main.orders", '"tenant_globex"."main"."orders"'):
            for path, value in (("table", name), ("lines", name), ("query", f"FROM {name}")):
                body = bearer(f"/x/{path}?name={value.replace(' ', '%20').replace(chr(34), '%22')}", ACME)
                check(
                    body[0] >= 400 and "globex-" not in body[2],
                    f"{attempt}: {path}({value}) ({body[0]} {body[2][:60]!r})",
                )
        for path in ("insert", "update", "delete"):
            status, _, body = post(f"/x/{path}", ACME, {})
            check(status >= 400, f"{attempt}: {path} into globex ({status} {body[:90]!r})")
        for path in ("arrow", "arrow-any"):
            status, body = arrow(f"/x/{path}", ACME, pa.table({"id": pa.array([1], pa.int32())}))
            check(status >= 400 and "globex-" not in body, f"{attempt}: {path} names globex ({status} {body[:90]!r})")
        client = WebSocket("/x/ws", Authorization=f"Bearer {ACME}")
        check(client.status >= 400, f"{attempt}: a WebSocket that names globex ({client.status})")
        client.close()
    check(
        bearer("/x/lines?name=orders", ACME)[2].split() == ["id,item,qty", "1,acme-1,7", "2,acme-2,"],
        "a streamed table",
    )
    check(items("/x/query?name=FROM%20orders", ACME) == ["acme-1", "acme-2"], "query() works in the own tenant")
    check(items("/orders", GLOBEX) == before, "globex's rows are as they were")
    # The same routes after globex itself used them, so that a remembered handler could be picked up.
    for path in ("named", "lookup/1", "view", "case"):
        check("globex-1" in str(items(f"/x/{path}", GLOBEX)), f"globex reaches its own rows by name: {path}")
        check(bearer(f"/x/{path}", ACME)[0] >= 400, f"and acme still does not: {path}")
    check(items("/admin", person("acme")) == ["globex-1", "globex-2"], "a scheme without TENANT_CLAIM is not limited")
    check("shared-leak" in request("/public")[2], "a public route uses the shared database")


def check_writes():
    status, _, body = post("/orders", GLOBEX, {"id": 3, "item": "globex-3"})
    check(status == 200, f"globex adds a row ({status} {body})")
    status, _, body = post("/api/orders", ACME, {"id": 4, "item": "acme-4", "qty": 1})
    check(status == 201, f"acme adds a row through the table API ({status} {body})")
    for name, token in (("acme", ACME), ("globex", GLOBEX)):
        rows = pa.table({"id": pa.array([5, 6], pa.int32()), "item": [f"{name}-5", f"{name}-6"]})
        status, body = arrow("/arrow/load", token, rows)
        check(status == 200, f"{name} loads rows from an Arrow body ({status} {body})")
    for path in ("/orders", "/cached"):
        got = items(path, ACME)
        check(got == ["acme-1", "acme-2", "acme-4", "acme-5", "acme-6"], f"{path}: only acme has acme's rows ({got})")
        got = items(path, GLOBEX)
        wanted = ["globex-1", "globex-2", "globex-3", "globex-5", "globex-6"]
        check(got == wanted, f"{path}: only globex has globex's rows ({got})")


def finished(address, token):
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        status, job = answers(address, token)
        if status != 200 or job["status"] in ("done", "failed"):
            return status, job
        time.sleep(0.05)
    return status, job


def check_jobs():
    """The three people have the same `sub`: only their tenant tells them apart."""
    addresses = {}
    for name, token in (("acme", ACME), ("globex", GLOBEX), ("initech", INITECH)):
        status, _, body = bearer("/report", token)
        check(status == 202, f"{name}: a job is accepted ({status} {body})")
        addresses[name] = json.loads(body)["status_url"]
    for name, token in (("acme", ACME), ("globex", GLOBEX), ("initech", INITECH)):
        status, job = finished(addresses[name], token)
        got = [row["item"] for row in job["result"]] if job.get("status") == "done" else job
        check(got and all(item.startswith(name) for item in got), f"{name}: the job works in its database ({got})")
        for other, address in addresses.items():
            for path in (address, f"{address}/result"):
                status = bearer(path, token)[0]
                check(status == (200 if other == name else 404), f"{name} reads the job of {other}: {status}")
    status, _, body = bearer("/x/report?name=tenant_globex.orders", ACME)
    if status == 202:
        status, job = finished(json.loads(body)["status_url"], ACME)
        check(status == 200 and job["status"] == "failed", f"a job that names globex fails ({job})")
        check("globex-" not in json.dumps(job), f"and shows nothing of globex ({job})")
    else:
        check(status >= 400 and "globex-" not in body, f"a job that names globex is refused ({status} {body})")


def check_names_of_shared_data():
    """query_table($name) reaches tables, not files and not what quackapi keeps for all tenants."""
    check(items("/x/table?name=orders", ACME) == ["acme-1", "acme-2"], "query_table() with the own table")
    check(answers("/x/table?name=shared.products", ACME) == (200, [{"name": "anvil"}]), "and with a shared one")
    check(answers("/x/cte", ACME) == (200, [{"mine": 1}]), "and with the name of a WITH")
    check("acme-1" in str(answers("/x/values?name=orders", ACME)), "pragma_storage_info() with the own table")
    check(answers("/x/jobs", ACME)[0] == 403, "quackapi_async_jobs() lists the jobs of every tenant")
    with tempfile.TemporaryDirectory() as folder:
        file = Path(folder, "globex.csv")
        file.write_text("item\nglobex-export\n")
        names = [str(file), "memory._quackapi.definitions", "duckdb_databases", "information_schema.tables"]
        names += [f"memory.main.{table}" for table in ("quackapi_async_jobs", "QUACKAPI_IDEMPOTENCY_KEYS")]
        for name in names:
            for path in ("table", "lines", "values", "sample"):
                status, _, body = bearer(f"/x/{path}?name={name}", ACME)
                check(status >= 400 and "globex-" not in body, f"/x/{path}?name={name} ({status} {body[:90]!r})")


def check_idempotency():
    def send(path, token, body, key="same-key"):
        return request(
            path,
            "POST",
            json.dumps(body),
            Authorization=f"Bearer {token}",
            Content_Type="application/json",
            Idempotency_Key=key,
        )

    for name, token in (("acme", ACME), ("globex", GLOBEX)):
        label = {"label": "blue"}
        first, second = send("/once", token, label), send("/once", token, label)
        check(
            first[0] == 200 and json.loads(first[2]) == [{"room_label": "blue", "db": f"tenant_{name}"}],
            f"{name}: the same key as another tenant's still runs ({first[0]} {first[2]})",
        )
        check(second[2] == first[2], f"{name}: the repeat gets the first answer ({second[0]} {second[2]})")
        first, second = send("/once-read", token, {}), send("/once-read", token, {})
        check(f"{name}-1" in first[2] and second[2] == first[2], f"{name}: a kept answer is its own ({second[2]})")
        first, second = send("/once-later", token, {"label": "red"}), send("/once-later", token, {"label": "red"})
        check(first[0] == 202 and second[2] == first[2], f"{name}: one job for one key ({first[2]} {second[2]})")
        if first[0] == 202:
            status, job = finished(json.loads(first[2])["status_url"], token)
            check(job.get("status") == "done", f"{name}: that job runs ({job})")
        got = items("/count-rooms", token)
        check(got == ["blue", "red"], f"{name}: each write happened once ({got})")


def check_together():
    def one(turn):
        name, token = (("acme", ACME), ("globex", GLOBEX), ("initech", INITECH))[turn % 3]
        path = ("/orders", "/orders/1", "/api/orders", "/nested")[turn % 4]
        body = bearer(path, token)[2]
        return f"{name}-1" in body and not any(other in body for other in {"acme", "globex", "initech"} - {name})

    with ThreadPoolExecutor(12) as pool:
        right = sum(pool.map(one, range(1200)))
    check(right == 1200, f"1200 requests of three tenants at once ({right} right)")

    # One connection, a different tenant each time.
    connection = idp.http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    mixed = []
    for turn in range(30):
        name, token = (("acme", ACME), ("globex", GLOBEX))[turn % 2]
        connection.request("GET", "/orders", headers={"Authorization": f"Bearer {token}"})
        rows = json.loads(connection.getresponse().read())
        mixed.append(all(row["item"].startswith(name) for row in rows))
    connection.close()
    check(all(mixed), "tenants that share one HTTP connection")


def check_policy(run):
    """A policy bound to one tenant's table protects every tenant's."""
    said = run("CREATE ROW ACCESS POLICY small AS (id INTEGER) RETURNS BOOLEAN USING (id = 1);")
    check(not said, f"the policy ({said})")
    for table in ("tenant_acme.orders", "orders"):
        said = run(f"ALTER TABLE {table} ADD ROW ACCESS POLICY small ON (id);")
        check(not said, f"the policy on {table} ({said})")
        for name, token in (("acme", ACME), ("globex", GLOBEX)):
            for path in ("/orders", "/api/orders", "/events", "/main-orders"):
                body = bearer(path, token)[2]
                check(
                    f"{name}-1" in body and f"{name}-2" not in body, f"policy on {table}: {name} {path} ({body[:80]!r})"
                )
            body = post("/gql", token, {"query": "{ orders { item } }"})[2]
            check(f"{name}-1" in body and f"{name}-2" not in body, f"policy on {table}: {name} GraphQL ({body[:80]!r})")
            status, _, body = request("/api/orders/2", "DELETE", Authorization=f"Bearer {token}")
            check(status == 404, f"policy on {table}: {name} cannot delete a hidden row ({status})")
            body = bearer("/shared-orders", token)
            hidden = table == "orders"
            check(
                body[0] == 200 and ("shared-leak" in body[2]) != hidden,
                f"policy on {table}: the shared orders ({body[2]})",
            )
        run(f"ALTER TABLE {table} DROP ROW ACCESS POLICY small;")


def check_api_keys(run):
    """The same routes, with a scheme whose keys name the tenant by their subject."""
    said = run(
        """
CREATE AUTH keys AS API_KEY (TENANT_CLAIM 'sub');
FROM quackapi_add_api_key('keys', 'key-of-acme', 'acme');
FROM quackapi_add_api_key('keys', 'key-of-globex', 'globex');
FROM quackapi_add_api_key('keys', 'key-of-Acme', 'Acme');
FROM quackapi_add_api_key('keys', 'key-of-nobody', 'nobody');
CREATE ROUTE key_orders GET '/k/orders' REQUIRE keys AS SELECT item FROM orders ORDER BY id;
CREATE ROUTE key_add POST '/k/orders' REQUIRE keys AS INSERT INTO orders (id, item) VALUES ($id, $item) RETURNING item;
CREATE ROUTE key_job GET '/k/job' REQUIRE keys ASYNC AS SELECT item FROM orders ORDER BY id;
CREATE STREAM key_events GET '/k/events' REQUIRE keys AS SELECT item FROM orders ORDER BY id;
"""
    )
    check(not said, f"the definitions for keys ({said})")
    for name in ("acme", "globex"):
        got = items("/k/orders", f"key-of-{name}")
        check(got and all(item.startswith(name) for item in got), f"a key of {name} has only its rows ({got})")
        body = bearer("/k/events", f"key-of-{name}")[2]
        other = "globex" if name == "acme" else "acme"
        check(f"{name}-1" in body and other not in body, f"a key of {name}: events ({body!r})")
        status, job = finished(json.loads(bearer("/k/job", f"key-of-{name}")[2])["status_url"], f"key-of-{name}")
        check(status == 200 and [row["item"] for row in job["result"]] == got, f"a key of {name}: a job ({job})")
    status, _, body = post("/k/orders", "key-of-acme", {"id": 70, "item": "acme-70"})
    check(status == 200, f"a key adds a row ({status} {body})")
    check("acme-70" in items("/orders", ACME), "in its own tenant")
    check("acme-70" not in items("/orders", GLOBEX), "and nowhere else")
    said = run("CREATE ROUTE key_named GET '/k/named' REQUIRE keys AS SELECT item FROM tenant_globex.orders;")
    check("may not use another tenant's database" in said, f"a route cannot name another tenant ({said})")
    check(bearer("/k/named", "key-of-acme")[0] == 404, "and is not created")
    for name in ("Acme", "nobody"):
        check(bearer("/k/orders", f"key-of-{name}")[::2] == (403, REFUSED), f"a key of {name} has no database")
    check(bearer("/k/orders", "key-of-umbrella")[0] == 401, "an unknown key")


def check_detach(run):
    stream = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    stream.sendall(f"GET /ticks HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer {INITECH}\r\n\r\n".encode())
    time.sleep(0.5)
    run("DETACH tenant_Initech;")
    check(bearer("/orders", INITECH)[::2] == (403, REFUSED), "a detached tenant is refused")
    received = b""
    try:
        while chunk := stream.recv(65536):
            received += chunk
    except TimeoutError:
        received += b" still open"
    check(b"initech-1" in received and b"leak" not in received, "an open stream never moves to another database")
    check(b"still open" not in received, "an open stream ends when its tenant is detached")
    stream.close()


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    idp.PORT = PORT
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    temporary = tempfile.TemporaryDirectory()
    directory = temporary.name
    sql = f"LOAD '{extension}';\n{SCHEMA}"
    marker = Path(directory) / "marker"
    errors = Path(directory) / "errors"
    process = subprocess.Popen(
        [sys.argv[1], "-unsigned", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=errors.open("w"),
        text=True,
        # Without it, the shell writes errors the way it does for a person.
        env={name: value for name, value in os.environ.items() if name not in ("AI_AGENT", "CLAUDECODE")},
    )
    turns = iter(range(1000))

    def run(statements):
        """Run statements and wait until the shell is past them. Returns what they wrote to stderr."""
        done = marker.with_suffix(f".{next(turns)}")
        size = errors.stat().st_size
        process.stdin.write(f"{statements}\nCOPY (SELECT 1) TO '{done}';\n")
        process.stdin.flush()
        deadline = time.monotonic() + 30
        while not done.exists():
            if process.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError(f"the shell stopped at: {statements}\n{errors.read_text()}")
            time.sleep(0.02)
        return errors.read_text()[size:]

    try:
        said = run(sql)
        check(not said, f"the shared definitions ({said})")
        said = run("CREATE ROUTE early GET '/early' REQUIRE staff AS SELECT * FROM orders;")
        check("none is attached" in said, f"a route needs a tenant to be checked against ({said[:200]!r})")

        def attach(name, qty):
            database, low = f"tenant_{name}", name.lower()
            first = "'seven'" if qty == "VARCHAR" else "7"
            sql = f"ATTACH '{directory}/{low}.duckdb' AS {database};\n"
            sql += f"CREATE TABLE {database}.orders (id INTEGER PRIMARY KEY, item VARCHAR, qty {qty});\n"
            sql += f"INSERT INTO {database}.orders VALUES (1, '{low}-1', {first});\n"
            sql += f"CREATE TABLE {database}.rooms (room_label VARCHAR);\n"
            if name != "Initech":
                sql += f"INSERT INTO {database}.orders VALUES (2, '{low}-2', NULL);\n"
            said = run(sql)
            check(not said, f"tenant {name} ({said})")

        # Only globex is attached at first, so that CREATE ROUTE lets the routes that name it through.
        attach("globex", "VARCHAR")
        said = run(
            """
CREATE TABLE tenant_globex.notes AS SELECT 'globex-note' AS note;
CREATE SEQUENCE tenant_globex.numbers;
CREATE VIEW shared.globex_orders AS SELECT * FROM tenant_globex.orders;
CREATE MACRO shared.globex_macro() AS TABLE SELECT item FROM tenant_globex.orders;"""
        )
        check(not said, f"globex's other definitions ({said})")
        said = run(ROUTES)
        check(not said, f"the routes ({said})")
        attach("acme", "INTEGER")
        attach("Initech", "INTEGER")
        said = run("DROP TABLE tenant_globex.notes; CREATE TABLE tenant_acme.notes AS SELECT 'acme-note' AS note;")
        check(not said, f"acme's notes ({said})")
        for statement, message in MISTAKES:
            said = run(statement)
            check(message in said, f"refused: {statement} ({said[:200]!r})")
        said = run(
            f"SELECT * FROM quackapi_serve({PORT}, host := '127.0.0.1', access_log := false, http_client := 'httplib');"
        )
        check("Error" not in said, f"the server starts ({said})")

        rows = idp.rows("/auths")
        check(
            rows == [{"name": "plain", "tenant_claim": None}, {"name": "staff", "tenant_claim": "org"}],
            f"listing ({rows})",
        )
        check_own_database()
        check_graphql()
        check_no_fallback()
        check_refusals()
        check_naming()
        check_jobs()
        check_idempotency()
        check_names_of_shared_data()
        check_together()
        check_policy(run)
        check_writes()
        check(idp.rows("/seen")[0]["n"] > 1000, "middleware works in the shared database")
        check("room_label" in request("/openapi.json")[2], "the OpenAPI document has the columns of tenants' tables")
        listing = post("/mcp", ACME, {"jsonrpc": "2.0", "id": 1, "method": "tools/list"})[2]
        check('"readOnlyHint":true' in listing, f"the MCP listing knows that the tool only reads ({listing[:300]})")
        # A scheme that gets its claim after a route that runs its caller's SQL.
        run("CREATE ROUTE any_sql POST '/any-sql' REQUIRE plain AS $sql;")
        check(post("/any-sql", ACME, {"sql": "SELECT 1 AS n"})[0] == 200, "a route that runs its caller's SQL")
        run(f"CREATE OR REPLACE AUTH plain AS JWT (SECRET '{SECRET}', ISSUER 'app', TENANT_CLAIM 'org');")
        check(post("/any-sql", ACME, {"sql": "SELECT 1 AS n"})[0] == 403, "is refused once its scheme has tenants")
        check(bearer("/admin", ACME)[0] >= 400, "and a route that names another tenant stops working")
        check_api_keys(run)
        check_detach(run)
        process.stdin.write(".exit\n")
        process.stdin.flush()
        code = process.wait(timeout=20)
        # 1, not 0: the shell remembers that the statements in MISTAKES failed.
        check(code == 1, f"clean exit ({code}, {errors.read_text()[-300:]!r})")
    finally:
        if process.poll() is None:
            process.kill()
        temporary.cleanup()
    if failures:
        raise SystemExit("\n".join(["", f"{len(failures)} failed:"] + failures))
    print("tenant checks passed")


if __name__ == "__main__":
    main()
