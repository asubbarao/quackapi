"""Check stage times, traces, /metrics and the live tail against a running server and a small trace collector.

Usage: python test/python/test_monitoring.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import re
import sys
import threading
import time
import urllib.error
import urllib.request
from http.client import IncompleteRead
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from test_live_requests import Shell, check

PORT = 29381
TRACE = "4bf92f3577b34da6a3ce929d0e0e4736"
PARENT = "00f067aa0ba902b7"
STAGES = ["route", "auth", "setup", "params", "prepare", "bind", "execute", "encode", "finish"]


class Collector(BaseHTTPRequestHandler):
    """Keeps what an OpenTelemetry collector would receive."""

    received = []
    status = 200

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.received.append((self.path, dict(self.headers), body))
        self.send_response(self.status)
        self.end_headers()

    def log_message(self, *_):
        pass


def get(path, headers=None):
    request = urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", headers=headers or {})
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            return response.status, response.headers, response.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.headers, error.read().decode()


def requests(shell, where):
    return shell.until(f"FROM quackapi_requests() WHERE {where}", lambda rows: len(rows) > 0, f"request with {where}")


def exported_spans():
    spans = []
    for _, _, body in Collector.received:
        for resource in json.loads(body)["resourceSpans"]:
            for scope in resource["scopeSpans"]:
                spans += scope["spans"]
    return spans


def attributes(span):
    return {entry["key"]: next(iter(entry["value"].values())) for entry in span["attributes"]}


def test_stages_add_up(shell):
    # Each route's first request plans it twice, which is the slower path.
    get("/item/1", {"X-Request-ID": "first"})
    get("/rows")
    check(requests(shell, "request_id = 'first'")[0]["execution_path"] == "replanned", "first request")
    for path in ("/item/1", "/item/x", "/nope", "/rows"):
        get(path, {"X-Request-ID": f"stages{path}"})
    requests(shell, "request_id = 'stages/rows'")
    rows = shell.query("FROM quackapi_requests() WHERE starts_with(request_id, 'stages')")
    check(len(rows) == 4, f"four requests: {rows}")
    columns = [{"prepare": "sql_prepare_ms", "execute": "sql_execute_ms"}.get(s, f"{s}_ms") for s in STAGES]
    for row in rows:
        total = sum(row[column] or 0 for column in columns)
        check(abs(total - row["duration_ms"]) < 0.2, f"stages add up to {total}: {row}")
    by_path = {row["path"]: row for row in rows}
    check(by_path["/item/1"]["execution_path"] == "direct", f"path: {by_path['/item/1']}")
    check(by_path["/item/x"]["execution_path"] is None, "a request that failed validation runs nothing")
    check(by_path["/item/x"]["sql_execute_ms"] is None, "and spends no time running it")
    check(by_path["/nope"]["auth_ms"] is None, "a request without a route")
    check(by_path["/rows"]["execution_path"] == "planned", f"path: {by_path['/rows']}")


def test_only_new_requests(shell):
    last = shell.query("SELECT max(seq) AS seq FROM quackapi_requests()")[0]["seq"]
    check(shell.query(f"FROM quackapi_requests(after := {last})") == [], "nothing after the last request")
    get("/item/5")
    rows = shell.until(f"FROM quackapi_requests({PORT}, after := {last})", len, "one new request")
    check([row["path"] for row in rows] == ["/item/5"] and rows[0]["seq"] > last, f"new requests: {rows}")
    check(shell.query("SELECT count(*) AS n FROM quackapi_requests(after := NULL)")[0]["n"] > 1, "after NULL")


def test_caller_trace_is_continued_and_exported(shell):
    get("/trace/1")  # so that the route is known
    status, _, body = get("/trace/9?secret=hunter2", {"traceparent": f"00-{TRACE}-{PARENT}-01", "X-Request-ID": "t1"})
    check(status == 200 and json.loads(body)[0]["trace_id"] == TRACE, f"$trace_id: {body}")
    span_id = json.loads(body)[0]["span_id"]
    requests(shell, "request_id = 't1'")
    shell.query("FROM quackapi_telemetry_flush()")
    spans = [span for span in exported_spans() if span["traceId"] == TRACE]
    server = [span for span in spans if span["kind"] == 2]
    check(len(server) == 1, f"one server span: {spans}")
    server = server[0]
    check(server["spanId"] == span_id and server["parentSpanId"] == PARENT, f"IDs: {server}")
    check(server["name"] == "GET /trace/:id", f"name: {server}")
    expected = {
        "http.request.method": "GET",
        "http.response.status_code": "200",
        "http.route": "/trace/:id",
        "quackapi.request_id": "t1",
        "quackapi.route_name": "trace",
        "quackapi.execution_path": "direct",
    }
    check(attributes(server) == expected, f"attributes: {attributes(server)}")
    children = [span for span in spans if span["kind"] == 1]
    check([span["name"] for span in children] == STAGES, f"stages: {children}")
    check(all(span["parentSpanId"] == span_id for span in children), "the request is the stages' parent")
    check(len({span["spanId"] for span in spans}) == len(spans), "span IDs differ")
    for before, after in zip(children, children[1:]):
        check(before["endTimeUnixNano"] == after["startTimeUnixNano"], "stages follow each other")
    check(children[0]["startTimeUnixNano"] == server["startTimeUnixNano"], "stages start with the request")
    path, headers, body = Collector.received[0]
    check(path == "/v1/traces" and headers["Content-Type"] == "application/json", f"request: {path} {headers}")
    check(headers.get("X-Collector-Key") == "k1", f"otlp_headers: {headers}")
    resource = json.loads(body)["resourceSpans"][0]["resource"]
    check(attributes(resource) == {"service.name": "shop", "service.version": "1.4.2"}, f"resource: {resource}")
    everything = b"".join(body for _, _, body in Collector.received)
    for private in (b"hunter2", b"/trace/9", b"SELECT", b"127.0.0.1"):
        check(private not in everything, f"{private} was exported")


def test_callers_choice_not_to_sample(shell):
    trace = "a" * 32
    get("/trace/1", {"traceparent": f"00-{trace}-{PARENT}-00", "X-Request-ID": "t2"})
    row = requests(shell, "request_id = 't2'")[0]
    check(row["trace_id"] == trace and row["sampled"] is False, f"kept, not sampled: {row}")
    shell.query("FROM quackapi_telemetry_flush()")
    check(not [span for span in exported_spans() if span["traceId"] == trace], "exported against the caller's wish")


def test_spans_function(shell):
    spans = shell.query(f"FROM quackapi_spans() WHERE trace_id = '{TRACE}'")
    exported = [span for span in exported_spans() if span["traceId"] == TRACE]
    check([span["span_id"] for span in spans] == [span["spanId"] for span in exported], "the same IDs as exported")
    check([span["name"] for span in spans] == ["GET /trace/:id"] + STAGES, f"spans: {spans}")
    check(spans[0]["kind"] == "server" and spans[0]["attributes"]["http.route"] == "/trace/:id", f"{spans[0]}")


def test_collector_down_loses_traces_only(shell):
    Collector.status = 503
    get("/item/2", {"X-Request-ID": "down"})
    requests(shell, "request_id = 'down'")
    shell.query("FROM quackapi_telemetry_flush()")
    status = shell.query("FROM quackapi_telemetry_status() WHERE sink = 'otlp'")[0]
    check(status["dropped_total"] >= 1 and "503" in status["last_error"], f"status: {status}")
    check("k1" not in json.dumps(status), "the status shows no credentials")
    check(get("/item/2")[0] == 200, "requests go on")
    Collector.status = 200


def timings(headers):
    """The entries of Server-Timing by name, as (description, milliseconds)."""
    entries = {}
    for entry in (headers["Server-Timing"] or "").split(", "):
        name, *rest = entry.split(";")
        values = dict(value.split("=", 1) for value in rest)
        entries[name] = (values.get("desc", "").strip('"'), float(values.get("dur", "nan")))
    return entries


def test_server_timing(shell):
    check(get("/rows")[1]["Server-Timing"] is None, "off unless asked for")
    shell.query("FROM quackapi_stop()")
    serve(shell, "server_timing := true, max_request_bytes := 1000")
    _, headers, _ = get("/slow")
    seen = timings(headers)
    row = requests(shell, f"request_id = '{headers['X-Request-ID']}'")[0]
    sql = row["sql_prepare_ms"] + row["sql_execute_ms"]
    check(seen["request"][0] == headers["X-Request-ID"], f"the request ID: {headers}")
    check(sql > 5 and abs(seen["sql"][1] - sql) < 0.01, f"the time of the SQL: {seen}, {row}")
    check(row["duration_ms"] <= seen["request"][1] < row["duration_ms"] + 50, f"all of the time: {seen}, {row}")
    for path, status in (("/nope", 404), ("/item/x", 422), ("/openapi.json", 200), ("/ndjson", 200)):
        found, headers, _ = get(path)
        seen = timings(headers)
        check(found == status and seen["request"][0] == headers["X-Request-ID"], f"{path}: {headers}")
        check("sql" not in seen or path == "/ndjson", f"{path} ran no SQL: {seen}")
    # A client chooses its ID, and must not end the quotes with it.
    _, headers, _ = get("/item/1", {"X-Request-ID": 'a"b\\c, sql;dur=9'})
    check(headers["Server-Timing"].startswith('request;desc="a\\"b\\\\c,sql;dur=9";dur='), f"quotes: {headers}")
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=10)
    connection.request("POST", "/item/1", b"x" * 5000)
    response = connection.getresponse()
    check(response.status == 413 and 0 <= timings(response.headers)["request"][1] < 5000, f"{response.headers}")
    shell.query("FROM quackapi_stop()")
    serve(shell)


def test_metrics(shell):
    check(get("/metrics")[0] == 401, "metrics need a key")
    status, headers, text = get("/metrics", {"X-API-Key": "metrics-key"})
    check(status == 200 and headers["Content-Type"].startswith("text/plain"), f"metrics: {status} {headers}")
    check("hunter2" not in text and "/trace/9" not in text and "SELECT" not in text, "metrics hold no request data")
    samples, types, seen = {}, {}, []
    for line in text.splitlines():
        if line.startswith("# TYPE "):
            _, _, name, kind = line.split(" ")
            check(name not in types, f"{name} appears twice")
            types[name] = kind
            seen.append(name)
        elif not line.startswith("# HELP "):
            match = re.fullmatch(r'([a-z_]+)(\{(?:[a-z_]+="(?:[^"\\]|\\.)*",?)*\})? (\S+)', line)
            check(match, f"not a sample: {line}")
            check(match[1].startswith(seen[-1]), f"{line} is under {seen[-1]}")
            samples[match[1] + (match[2] or "")] = float(match[3])
    item = f'port="{PORT}",route="item",path="/item/:id"'
    good = samples[f'quackapi_requests_total{{{item},result="ok"}}']
    bad = samples[f'quackapi_requests_total{{{item},result="client_error"}}']
    check(good >= 3 and bad == 1, f"requests: {good} {bad}")
    check(samples[f"quackapi_request_duration_seconds_count{{{item}}}"] == good + bad, "count")
    buckets = [
        (float(re.search(r'le="([^"]+)"', name)[1]), value)
        for name, value in samples.items()
        if name.startswith("quackapi_request_duration_seconds_bucket") and 'route="item"' in name
    ]
    check(buckets == sorted(buckets) and buckets[0][0] == 0.000128, f"buckets: {buckets}")
    check([v for _, v in buckets] == sorted(v for _, v in buckets), f"buckets are cumulative: {buckets}")
    check(buckets[-1] == (float("inf"), good + bad), f"last bucket: {buckets[-1]}")
    seconds = samples[f"quackapi_request_duration_seconds_sum{{{item}}}"]
    stages = sum(samples[f'quackapi_request_stage_seconds_total{{{item},stage="{stage}"}}'] for stage in STAGES)
    check(0 < seconds < 5 and abs(seconds - stages) < 0.001, f"stages {stages} of {seconds}")
    check(samples[f'quackapi_workers_busy{{port="{PORT}"}}'] >= 1, "the scrape itself is busy")
    check(abs(samples[f'quackapi_start_time_seconds{{port="{PORT}"}}'] - time.time()) < 120, "start time")
    check(samples["quackapi_duckdb_memory_limit_bytes"] > 0, "memory limit")
    rows = shell.query("SELECT DISTINCT name FROM quackapi_metrics()")
    check({row["name"] for row in rows} == {name.split("{")[0] for name in samples}, "rows and text agree")


def test_next_poll_starts_at_the_last_event(_):
    with urllib.request.urlopen(f"http://127.0.0.1:{PORT}/counter", timeout=10) as response:
        ids = [line for line in (next(response) for _ in range(9)) if line.startswith(b"id: ")]
    check(ids == [b"id: 1\n", b"id: 2\n", b"id: 3\n"], f"sse_id is what $last_id continues from: {ids}")


def test_live_tail(_):
    check(get("/tail")[0] == 401, "the tail needs a key")
    events, ready = [], threading.Event()

    def read():
        request = urllib.request.Request(f"http://127.0.0.1:{PORT}/tail", headers={"X-API-Key": "metrics-key"})
        with urllib.request.urlopen(request, timeout=10) as response:
            for line in response:
                if line.startswith(b"data: "):
                    events.append(json.loads(line[6:]))
                    ready.set()
                    if events[-1]["path"] == "/item/303":
                        return

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    check(ready.wait(10), "the tail starts with recent requests")
    time.sleep(0.5)
    started = time.monotonic()
    for i in (301, 302, 303):
        get(f"/item/{i}")
    reader.join(10)
    check(not reader.is_alive(), f"the tail shows new requests: {events[-3:]}")
    check(time.monotonic() - started < 2, "soon")
    check([event["path"] for event in events[-3:]] == ["/item/301", "/item/302", "/item/303"], f"{events[-3:]}")
    ids = [event["id"] for event in events]
    check(ids == sorted(set(ids)), "every request once, in order")


def test_stopping_ends_the_tail(shell):
    request = urllib.request.Request(f"http://127.0.0.1:{PORT}/tail", headers={"X-API-Key": "metrics-key"})
    with urllib.request.urlopen(request, timeout=20) as response:
        check(response.readline(), "the tail runs")
        started = time.monotonic()
        shell.query(f"FROM quackapi_stop({PORT})")
        try:
            response.read()
        except IncompleteRead:
            pass
    check(time.monotonic() - started < 3, "a stream without an end does not hold up a stop")


def test_sampling(shell):
    Collector.received.clear()
    serve(shell, "trace_sample := 0.5")
    for _ in range(200):
        get("/item/1")
    row = shell.until(
        "SELECT count(*) FILTER (sampled) AS sampled, count(*) AS n FROM quackapi_requests() WHERE route_name = 'item'",
        lambda rows: rows[0]["n"] == 200,
        "200 requests",
    )[0]
    check(60 < row["sampled"] < 140, f"about half: {row}")
    shell.query("FROM quackapi_telemetry_flush()")
    exported = [span for span in exported_spans() if span["name"] == "GET /item/:id"]
    check(len(exported) == row["sampled"], f"{len(exported)} exported of {row}")


def serve(shell, options=""):
    shell.query(
        f"""FROM quackapi_serve({PORT}, host := '127.0.0.1', access_log := false,
otlp_endpoint := 'http://127.0.0.1:{COLLECTOR_PORT}', otlp_headers := MAP {{'X-Collector-Key': 'k1'}},
service_name := 'shop', service_version := '1.4.2'{', ' + options if options else ''})"""
    )
    check(shell.query(f"FROM quackapi_wait({PORT}, 10000)")[0]["ready"], "server did not become ready")


def main():
    global COLLECTOR_PORT
    if len(sys.argv) != 3:
        raise SystemExit("Usage: test_monitoring.py DUCKDB_BINARY QUACKAPI_EXTENSION")
    collector = ThreadingHTTPServer(("127.0.0.1", 0), Collector)
    COLLECTOR_PORT = collector.server_port
    threading.Thread(target=collector.serve_forever, daemon=True).start()
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    shell = Shell(sys.argv[1])
    try:
        shell.query(
            f"""LOAD '{extension}';
CREATE TABLE numbers AS SELECT i FROM range(100) t(i);
CREATE AUTH scraper AS API_KEY;
SELECT * FROM quackapi_add_api_key('scraper', 'metrics-key', 'prometheus');
CREATE ROUTE item GET '/item/:id' AS SELECT $id::INTEGER AS id;
CREATE ROUTE rows GET '/rows' AS SELECT i FROM numbers;
CREATE ROUTE slow GET '/slow' AS SELECT count(DISTINCT hash(i, j)) AS n FROM numbers, range(20000) t(j);
CREATE ROUTE ndjson GET '/ndjson' FORMAT ndjson AS SELECT i FROM numbers;
CREATE ROUTE trace GET '/trace/:id' AS SELECT $trace_id AS trace_id, $span_id AS span_id;
CREATE ROUTE metrics GET '/metrics' REQUIRE scraper AS SELECT quackapi_metrics_text() AS text;
CREATE STREAM tail GET '/tail' REQUIRE scraper WITH (interval = '100ms') AS
SELECT seq AS id, method, path, status, duration_ms FROM quackapi_requests(after := $last_id);
CREATE STREAM counter GET '/counter' WITH (interval = '20ms') AS
SELECT coalesce($last_id::BIGINT, 0) + 1 AS sse_id, 'event' AS id"""
        )
        serve(shell)
        for test in (
            test_stages_add_up,
            test_only_new_requests,
            test_caller_trace_is_continued_and_exported,
            test_callers_choice_not_to_sample,
            test_spans_function,
            test_metrics,
            test_collector_down_loses_traces_only,
            test_live_tail,
            test_next_poll_starts_at_the_last_event,
            test_stopping_ends_the_tail,
            test_sampling,
            test_server_timing,
        ):
            test(shell)
            print("ok", test.__name__, flush=True)
    finally:
        shell.process.kill()
        shell.process.wait()


if __name__ == "__main__":
    main()
