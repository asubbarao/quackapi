"""Check Arrow answers and Arrow request bodies against the libraries people use: pyarrow, pandas, Polars and,
with node and apache-arrow installed, JavaScript.

Usage: uv run --with pyarrow --with pandas --with polars python test/python/test_arrow.py DUCKDB_BINARY
       QUACKAPI_EXTENSION [DIRECTORY_WITH_NODE_MODULES]
"""

import datetime
import decimal
import http.client
import io
import json
import random
import re
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path

import pandas
import polars
import pyarrow as pa
import pyarrow.compute
import pyarrow.ipc as ipc

PORT = 29374
STREAM = "application/vnd.apache.arrow.stream"
SETUP = """
SET threads = 2;
CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');
CREATE TABLE items (id BIGINT PRIMARY KEY, name VARCHAR NOT NULL, price DECIMAL(10, 2), feeling mood, added TIMESTAMP);
CREATE TABLE notes (owner VARCHAR, note VARCHAR);
INSERT INTO notes VALUES ('ann', 'hers'), ('bob', 'his'), ('ann', 'also hers');
CREATE TABLE counters (id INTEGER, n BIGINT);
INSERT INTO counters VALUES (1, 0);

CREATE ROUTE rows GET '/rows' AS SELECT i, 'name ' || i AS name FROM range($n::BIGINT) t(i);
CREATE ROUTE big GET '/big' FORMAT arrow WITH (stream := true) AS
  SELECT i, 'a name that takes some room ' || i AS name FROM range($n::BIGINT) t(i);
CREATE ROUTE shaped GET '/shaped' FORMAT arrow WITH (stream := true) AS
  SELECT i, 203 AS response_status, {'X-Rows': 'many'} AS response_headers FROM range(5) t(i);
CREATE ROUTE nothing GET '/nothing' FORMAT arrow EMPTY STATUS 404 WITH (stream := true) AS
  SELECT 1 AS x WHERE false;
CREATE ROUTE no_rows GET '/no-rows' FORMAT arrow WITH (stream := true) AS SELECT 1 AS x WHERE false;
CREATE ROUTE refused GET '/refused' FORMAT arrow WITH (stream := true) AS SELECT quackapi_error(403, 'Not today') AS x;
CREATE ROUTE broken GET '/broken' FORMAT arrow WITH (stream := true) AS
  SELECT CASE WHEN i = 1000000 THEN error('late') ELSE i::VARCHAR END AS i FROM range(2000000) t(i);
CREATE ROUTE types GET '/types' FORMAT arrow AS
  SELECT true AS b, -1::TINYINT AS i8, 1::UTINYINT AS u8, 2::SMALLINT AS i16, 3 AS i32, 4::BIGINT AS i64,
         18446744073709551615::UBIGINT AS u64, 170141183460469231731687303715884105727::HUGEINT AS huge,
         1.5::FLOAT AS f32, 2.5::DOUBLE AS f64, 12.34::DECIMAL(10, 2) AS price, 'żółw 🦆' AS text, 'happy'::mood AS feeling,
         '\\x00\\xFF'::BLOB AS bytes, DATE '2026-12-23' AS day, TIME '12:34:56.789' AS clock,
         TIMESTAMP '2026-12-23 12:34:56.789' AS moment, TIMESTAMPTZ '2026-12-23 12:34:56+00' AS instant,
         INTERVAL 3 DAY AS span, '550e8400-e29b-41d4-a716-446655440000'::UUID AS id, [1, NULL, 3] AS list,
         [1, 2, 3]::INTEGER[3] AS fixed, {'a': 1, 'b': ['sad'::mood]} AS record, MAP {'k': 'v'} AS lookup,
         NULL::INTEGER AS missing;

CREATE ROUTE load POST '/load' STATUS 201
  BODY ARROW (id BIGINT, name VARCHAR, price DECIMAL(10, 2), feeling mood, added TIMESTAMP) AS
  INSERT INTO items SELECT * FROM quackapi_body() RETURNING id;
CREATE ROUTE load_big POST '/load-big' BODY ARROW (i BIGINT, name VARCHAR) WITH (max_request_bytes := 200000000) AS
  SELECT count(*) AS n, sum(i)::BIGINT AS total, count(DISTINCT name) AS names FROM quackapi_body();
CREATE ROUTE anything POST '/anything' FORMAT arrow BODY ARROW AS SELECT * FROM quackapi_body();
CREATE ROUTE copied POST '/copied' FORMAT arrow BODY ARROW WITH (stream := true) AS SELECT * FROM quackapi_body();
CREATE ROUTE shown POST '/shown' BODY ARROW AS SELECT * FROM quackapi_body() WHERE i >= $least::INTEGER ORDER BY i;
CREATE ROUTE twice POST '/twice' BODY ARROW (i INTEGER) AS
  SELECT count(*) AS n FROM quackapi_body() a JOIN quackapi_body() b USING (i);
CREATE ROUTE count_up POST '/count-up' BODY ARROW (id INTEGER, step BIGINT) AS
  UPDATE counters SET n = n + b.step FROM quackapi_body() b WHERE counters.id = b.id RETURNING n;

CREATE ROUTE set_steps POST '/set-steps' BODY ARROW (id INTEGER, step BIGINT) AS $$
  LET sent AS SELECT * FROM quackapi_body();
  UPDATE counters SET n = step FROM sent WHERE counters.id = sent.id;
  SELECT count(*) AS sent, sum(n)::BIGINT AS total FROM sent JOIN counters USING (id);
$$;

CREATE AUTH keys AS API_KEY;
SELECT * FROM quackapi_add_api_key('keys', 'key-ann', 'ann');
SELECT * FROM quackapi_add_api_key('keys', 'key-bob', 'bob');
CREATE ROUTE my_notes GET '/my/notes' REQUIRE keys AS SELECT * FROM notes;
CREATE ROUTE known POST '/my/known' REQUIRE keys BODY ARROW (note VARCHAR) AS
  SELECT b.note, count(n.owner) AS found FROM quackapi_body() b LEFT JOIN notes n USING (note) GROUP BY ALL ORDER BY ALL;
CREATE ROUTE add_note POST '/my/notes' REQUIRE keys BODY ARROW (owner VARCHAR, note VARCHAR) AS
  INSERT INTO notes SELECT * FROM quackapi_body();
CREATE ROW ACCESS POLICY own_notes AS (owner VARCHAR) RETURNS BOOLEAN USING (owner = $claims_sub);
ALTER TABLE notes ADD ROW ACCESS POLICY own_notes ON (owner);
"""


def check(condition, message=""):
    if not condition:
        raise AssertionError(message)


def call(method, path, body=None, headers=None):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.request(method, path, body, headers or {})
    return connection.getresponse()


def arrow(path, headers=None):
    response = call("GET", path, headers={"Accept": STREAM, **(headers or {})})
    data = response.read()
    check(response.status == 200, (path, response.status, data[:500]))
    check(response.getheader("Content-Type") == STREAM, response.getheaders())
    return ipc.open_stream(data).read_all()


def stream_bytes(table, compression=None, **options):
    sink = io.BytesIO()
    with ipc.new_stream(sink, table.schema, options=ipc.IpcWriteOptions(compression=compression, **options)) as writer:
        writer.write_table(table)
    return sink.getvalue()


def file_bytes(table, compression=None):
    sink = io.BytesIO()
    with ipc.new_file(sink, table.schema, options=ipc.IpcWriteOptions(compression=compression)) as writer:
        writer.write_table(table)
    return sink.getvalue()


def post(path, body, headers=None):
    response = call("POST", path, body, {"Content-Type": STREAM, **(headers or {})})
    data = response.read()
    if response.getheader("Content-Type") == STREAM:
        return response.status, ipc.open_stream(data).read_all()
    return response.status, json.loads(data) if data else None


def resident_mib(pid):
    return int(re.search(r"VmRSS:\s+(\d+)", Path(f"/proc/{pid}/status").read_text())[1]) / 1024


def answers(pid):
    # The same route answers JSON or Arrow, as the client asks. Few large batches, not one per 2,048 rows.
    table = arrow("/rows?n=300000")
    check(table.num_rows == 300_000 and table["i"].to_pylist()[-1] == 299_999, table.num_rows)
    check(table["name"].to_pylist()[4242] == "name 4242")
    check(len(table.to_batches()) < 20, len(table.to_batches()))
    check(json.loads(call("GET", "/rows?n=2").read())[1] == {"i": 1, "name": "name 1"})

    # Collected answers keep their limit; a streamed one has none, and does not need the memory either.
    response = call("GET", "/rows?n=3000000", headers={"Accept": STREAM})
    check(response.status == 507, response.status)
    before = resident_mib(pid) if sys.platform == "linux" else None
    response = call("GET", "/big?n=6000000")
    check(response.getheader("Transfer-Encoding") == "chunked", response.getheaders())
    check(response.getheader("Content-Type") == STREAM, response.getheaders())
    rows = total = 0
    with ipc.open_stream(response) as reader:
        for batch in reader:
            rows += batch.num_rows
            total += pa.compute.sum(batch["i"]).as_py()
    check(rows == 6_000_000 and total == rows * (rows - 1) // 2, (rows, total))
    if before is not None:
        grown = resident_mib(pid) - before
        check(grown < 150, f"streaming took {grown:.0f} MiB")

    response = call("GET", "/shaped")
    check(response.status == 203 and response.getheader("X-Rows") == "many", (response.status, response.getheaders()))
    check(ipc.open_stream(response.read()).read_all().to_pydict() == {"i": [0, 1, 2, 3, 4]})
    check(call("GET", "/nothing").status == 404)
    check(call("GET", "/refused").status == 403)
    empty = arrow("/no-rows")
    check(empty.num_rows == 0 and empty.schema.names == ["x"], empty.schema)
    # A failure after the first rows must not look like a short answer.
    try:
        with ipc.open_stream(call("GET", "/broken")) as reader:
            for _ in reader:
                pass
        raise AssertionError("a broken answer looked complete")
    except (pa.ArrowInvalid, http.client.IncompleteRead, OSError):
        pass

    row = arrow("/types").to_pylist()[0]
    expected = {
        "b": True,
        "i8": -1,
        "u8": 1,
        "i16": 2,
        "i32": 3,
        "i64": 4,
        "u64": 2**64 - 1,
        "f32": 1.5,
        "f64": 2.5,
        "price": decimal.Decimal("12.34"),
        "text": "żółw 🦆",
        "feeling": "happy",
        "bytes": b"\x00\xff",
        "day": datetime.date(2026, 12, 23),
        "clock": datetime.time(12, 34, 56, 789000),
        "moment": datetime.datetime(2026, 12, 23, 12, 34, 56, 789000),
        "list": [1, None, 3],
        "fixed": [1, 2, 3],
        "record": {"a": 1, "b": ["sad"]},
        "lookup": [("k", "v")],
        "missing": None,
    }
    for name, value in expected.items():
        check(row[name] == value, (name, row[name], value))
    check(row["instant"].timestamp() == 1798029296, row["instant"])
    check(str(row["id"]) == "550e8400-e29b-41d4-a716-446655440000", row["id"])

    # The other two libraries read the same bytes.
    data = call("GET", "/big?n=100000").read()
    check(polars.read_ipc_stream(io.BytesIO(data))["i"].sum() == 4999950000)
    check(ipc.open_stream(data).read_pandas()["i"].sum() == 4999950000)


def bodies():
    now = datetime.datetime(2026, 12, 23, 1, 2, 3)
    items = pa.table(
        {
            "id": pa.array([1, 2, 3], pa.int32()),
            "name": ["one", "two", "three"],
            "price": pa.array([decimal.Decimal("1.50"), None, decimal.Decimal("3.25")], pa.decimal128(12, 2)),
            "feeling": pa.array(["sad", "happy", None]).dictionary_encode(),
            "added": pa.array([now, now, now], pa.timestamp("ms")),
            "ignored": [1, 2, 3],
        }
    )
    status, answer = post("/load", stream_bytes(items))
    check((status, answer) == (201, [{"id": 1}, {"id": 2}, {"id": 3}]), (status, answer))
    # All or nothing: a duplicate in the last row undoes the whole insert.
    again = items.set_column(0, "id", pa.array([10, 11, 1]))
    check(post("/load", stream_bytes(again))[0] == 409)
    check(post("/load", stream_bytes(items.set_column(0, "id", pa.array([10, 11, 12]))))[0] == 201)

    # Every way the libraries write it.
    many = pa.table({"i": range(500_000), "name": [f"name {i % 1000}" for i in range(500_000)]})
    wanted = (200, [{"n": 500_000, "total": 124999750000, "names": 1000}])
    pandas_frame = many.to_pandas()
    polars_frame = polars.from_arrow(many)
    feather = io.BytesIO()
    pandas_frame.to_feather(feather)
    written = {"pandas feather": feather.getvalue()}
    for compression in (None, "zstd", "lz4"):
        written[f"stream {compression}"] = stream_bytes(many, compression)
        written[f"file {compression}"] = file_bytes(many, compression)
        sink = io.BytesIO()
        polars_frame.write_ipc_stream(sink, compression=compression or "uncompressed")
        written[f"polars {compression}"] = sink.getvalue()
    encoded = many.set_column(1, "name", many["name"].dictionary_encode())
    written["dictionary"] = stream_bytes(encoded, "zstd")
    for name, body in written.items():
        answer = post("/load-big", body)
        check(answer == wanted, (name, answer))

    # Columns nobody declared, and every type back as it came.
    mixed = pa.table(
        {
            "i": pa.array([1, None, 3], pa.int16()),
            "text": pa.array(["a", "a string that is longer than twelve", None], pa.string_view()),
            "large": pa.array(["x", None, "z"], pa.large_string()),
            "bytes": pa.array([b"\x00", b"", None], pa.binary()),
            "nested": [[{"a": 1}], [], None],
            "when": pa.array([now, None, now], pa.timestamp("us", tz="UTC")),
            "clock": pa.array([datetime.time(1, 2), None, datetime.time(23, 59, 59)], pa.time64("us")),
            "id": pa.array([uuid.uuid4().bytes for _ in range(3)], pa.uuid()),
            "tiny": pa.array([1.5, None, -2], pa.float32()),
        }
    )
    for path in ("/anything", "/copied"):
        status, back = post(path, stream_bytes(mixed))
        check(status == 200, back)
        for name in mixed.schema.names:
            wanted = [str(value) for value in mixed[name].to_pylist()] if name == "id" else mixed[name].to_pylist()
            check(back[name].to_pylist() == wanted, (path, name, back[name], wanted))
    # Several batches, one of them empty, and slices whose buffers start in the middle.
    whole = mixed.to_batches()[0]
    batches = pa.Table.from_batches([whole.slice(1), whole.slice(0, 0), whole.slice(2, 1)])
    check(post("/anything", stream_bytes(batches))[1]["i"].to_pylist() == [None, 3, 3])

    shown = pa.table({"i": [3, 1, 2]})
    check(post("/shown?least=2", stream_bytes(shown)) == (200, [{"i": 2}, {"i": 3}]))
    check(post("/shown?least=x", stream_bytes(shown))[0] == 422)
    check(post("/shown", stream_bytes(shown))[0] == 422)
    check(post("/twice", stream_bytes(shown)) == (200, [{"n": 3}]))
    check(post("/load-big", stream_bytes(many.slice(0, 0))) == (200, [{"n": 0, "total": None, "names": 0}]))


def refusals():
    good = stream_bytes(pa.table({"i": range(1000), "name": ["x" * 50] * 1000}))

    def refused(path, body, status, part, headers=None):
        answer = post(path, body, headers)
        check(answer[0] == status, (path, answer))
        check(part in json.dumps(answer[1]), (path, part, answer))

    refused("/load-big", good, 415, "vnd.apache.arrow.stream", {"Content-Type": "application/json"})
    refused("/load-big", b"", 422, "arrow_invalid")
    refused("/load-big", b"not arrow at all", 422, "arrow_invalid")
    refused("/load-big", good[: len(good) // 2], 422, "arrow_invalid")
    # Every column that is not there, at once.
    refused("/load", stream_bytes(pa.table({"id": [1], "price": [1]})), 422, '["body", "name"]')
    refused("/load", stream_bytes(pa.table({"id": [1], "price": [1]})), 422, '["body", "added"]')
    # A value or a type that does not fit a declared column, or the handler's own SQL.
    refused("/load-big", stream_bytes(pa.table({"i": ["one"], "name": ["x"]})), 422, "value_error")
    refused("/load-big", stream_bytes(pa.table({"i": [[1]], "name": ["x"]})), 422, "value_error")
    refused("/shown?least=1", stream_bytes(pa.table({"j": [1]})), 422, "value_error")
    same_key = pa.array([[("k", 1), ("k", 2)]], pa.map_(pa.string(), pa.int32()))
    refused("/anything", stream_bytes(pa.table({"m": same_key})), 422, "duplicate key")
    # Text that is not UTF-8 and times outside a day would break whoever reads the table later.
    wrong_text = pa.Array.from_buffers(pa.binary(), 1, pa.array([b"\xff\xfe"]).buffers()).view(pa.string())
    refused("/anything", stream_bytes(pa.table({"i": wrong_text})), 422, "UTF-8")
    refused("/anything", stream_bytes(pa.table({"i": pa.ListArray.from_arrays([0, 1], wrong_text)})), 422, "UTF-8")
    late = pa.array([90_000_000_000], pa.int64()).view(pa.time64("us"))
    refused("/anything", stream_bytes(pa.table({"i": late})), 422, "time outside of a day")
    huge = pa.array([decimal.Decimal(10**30)], pa.decimal128(38, 0)).buffers()
    huge = pa.Array.from_buffers(pa.decimal128(9, 0), 1, huge)
    refused("/anything", stream_bytes(pa.table({"i": huge})), 422, "more digits than its type")
    # A message that claims to be longer than what was sent must not have that much memory set aside.
    messages = pa.ipc.MessageReader.open_stream(good)
    messages.read_next_message()
    claimed = messages.read_next_message().body.size.to_bytes(8, "little")
    check(good.count(claimed) == 1, good.count(claimed))
    refused("/anything", good.replace(claimed, (1 << 40).to_bytes(8, "little")), 422, "bytes are left")
    # The limit counts what the data takes once it is unpacked.
    zeros = pa.table({"i": pa.array([0] * 4_000_000, pa.int64())})
    for compression in ("zstd", "lz4"):
        body = stream_bytes(zeros, compression)
        check(len(body) < 1 << 20, len(body))
        refused("/anything", body, 422, "arrow_invalid")
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    connection.putrequest("POST", "/anything")
    connection.putheader("Content-Type", STREAM)
    connection.putheader("Content-Length", str(9 << 20))
    connection.endheaders()
    check(connection.getresponse().status == 413)


def rules():
    ann, bob = {"X-API-Key": "key-ann"}, {"X-API-Key": "key-bob"}
    check(call("GET", "/my/notes", headers={"Accept": STREAM}).status == 401)
    check(arrow("/my/notes", ann)["note"].to_pylist() == ["hers", "also hers"])
    check(arrow("/my/notes", bob)["note"].to_pylist() == ["his"])
    body = stream_bytes(pa.table({"note": ["hers", "his"]}))
    check(post("/my/known", body)[0] == 401)
    check(post("/my/known", b"not arrow")[0] == 401, "the body was read before the key")
    seen = post("/my/known", body, ann)
    check(seen == (200, [{"note": "hers", "found": 1}, {"note": "his", "found": 0}]), seen)
    # A route may not write to a table with a policy, however the rows arrive.
    check(post("/my/notes", stream_bytes(pa.table({"owner": ["bob"], "note": ["x"]})), ann)[0] == 403)


def encodings_that_duckdb_cannot_read():
    """Each of these made DuckDB fail an internal check, after which it refused every query until a restart, or kept a
    worker busy for minutes."""
    one = pa.array([0, 0], pa.int32())
    coded = pa.DictionaryArray.from_arrays(one, pa.array(["x"]))
    runs = pa.RunEndEncodedArray.from_arrays(pa.array([2], pa.int32()), pa.array(["x"]))
    tensor = pa.list_(pa.list_(pa.list_(pa.int8(), 1000), 1000), 1000)
    refused = {
        "a dictionary of structs": pa.DictionaryArray.from_arrays(one, pa.array([{"a": 1}])),
        "a dictionary in lists": pa.ListArray.from_arrays(pa.array([0, 0, 0], pa.int32()), coded),
        "runs in lists": pa.ListArray.from_arrays(pa.array([0, 0, 2], pa.int32()), runs),
        "runs of a dictionary": pa.RunEndEncodedArray.from_arrays(pa.array([2, 5], pa.int32()), coded),
        "a billion values a row": pa.array([], tensor),
        "a billion NULLs": pa.Array.from_buffers(pa.null(), 10**9, [None], 10**9),
    }
    for name, column in refused.items():
        status, answer = post("/anything", stream_bytes(pa.table({"c": column})))
        check(status == 422 and "arrow_invalid" in json.dumps(answer), (name, status, answer))
        check(post("/anything", stream_bytes(pa.table({"c": [1]})))[0] == 200, f"the server answers after {name}")
    wide = pa.Table.from_arrays([pa.array([1])] * 20000, names=[f"c{i}" for i in range(20000)])
    check(post("/anything", stream_bytes(wide))[0] == 422, "20,000 columns")
    fine = pa.table(
        {"runs": runs, "coded": coded, "both": pa.StructArray.from_arrays([coded], ["s"]), "n": pa.nulls(2)}
    )
    status, back = post("/anything", stream_bytes(fine))
    check(status == 200 and back.to_pylist() == fine.to_pylist(), (status, back))


def writers_at_once():
    body = stream_bytes(pa.table({"id": pa.array([1], pa.int32()), "step": [1]}))
    statuses = []

    def add():
        for _ in range(25):
            statuses.append(post("/count-up", body)[0])

    threads = [threading.Thread(target=add) for _ in range(4)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    check(statuses == [200] * 100, statuses)
    check(post("/count-up", body)[1] == [{"n": 101}])
    # Several statements read the same body, on a repeated request too.
    for step in (7, 8):
        sent = pa.table({"id": pa.array([1], pa.int32()), "step": [step]})
        answer = post("/set-steps", stream_bytes(sent))[1]
        check(answer == [{"sent": 1, "total": step}], answer)


def broken_bytes():
    """Damaged input may be refused or, where the damage hit only values, taken. The server must live."""
    table = pa.table(
        {
            "i": pa.array([1, None, 3] * 20),
            "s": pa.array(["a", "bb", None] * 20).dictionary_encode(),
            "v": pa.array(["a view longer than twelve bytes", None, "c"] * 20, pa.string_view()),
            "l": [[1, 2], None, []] * 20,
            "d": pa.array([decimal.Decimal("1.5")] * 60, pa.decimal128(9, 2)),
            "t": pa.array([datetime.time(1)] * 60, pa.time32("s")),
        }
    )
    seeds = [stream_bytes(table), stream_bytes(table, "zstd"), stream_bytes(table, "lz4"), file_bytes(table)]
    chance = random.Random(7)
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    seen = {}
    for _ in range(4000):
        data = bytearray(chance.choice(seeds))
        for _ in range(chance.choice([1, 1, 2, 8])):
            data[chance.randrange(len(data))] = chance.choice([0, 1, 0x7F, 0x80, 0xFF, chance.randrange(256)])
        if chance.random() < 0.1:
            del data[chance.randrange(len(data)) :]
        path = chance.choice(["/anything", "/shown?least=0"])
        connection.request("POST", path, bytes(data), {"Content-Type": STREAM})
        response = connection.getresponse()
        answer = response.read()
        seen[response.status] = seen.get(response.status, 0) + 1
        check(response.status in (200, 422), (path, response.status, answer[:500], bytes(data).hex()))
    check(seen.get(200) and seen.get(422), seen)


def javascript(modules):
    script = Path(__file__).parent / "arrow_client.mjs"
    subprocess.run(["node", str(script), f"http://127.0.0.1:{PORT}", modules], check=True, timeout=60)


def main():
    binary, extension = sys.argv[1:3]
    server = subprocess.Popen(
        [binary, "-unsigned", "-no-agent", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        text=True,
    )
    try:
        load = "" if extension == "-" else f"LOAD '{extension}';"
        server.stdin.write(
            f"{load}\n{SETUP}\nFROM quackapi_serve({PORT}, block := false, access_log := false, "
            "max_request_bytes := 200000000);\n"
        )
        server.stdin.flush()
        for _ in range(100):
            try:
                call("GET", "/health").read()
                break
            except ConnectionError:
                time.sleep(0.1)
        parts = [
            lambda: answers(server.pid),
            bodies,
            refusals,
            rules,
            writers_at_once,
            encodings_that_duckdb_cannot_read,
            broken_bytes,
        ]
        if len(sys.argv) > 3:
            parts.append(lambda: javascript(sys.argv[3]))
        for part in parts:
            part()
            check(server.poll() is None, "the server ended")
        check(call("GET", "/rows?n=1").status == 200)
        print("Arrow: OK")
    finally:
        server.kill()
        server.wait()


if __name__ == "__main__":
    main()
