#!/usr/bin/env python3
"""Architecture benchmark: what happens around the query, not how fast the query is.

    python3 run.py --duckdb duckdb --quackapi quackapi --python .venv/bin/python [--quack quack] [--shellfs shellfs]

--quackapi, --quack and --shellfs take an extension name or a file. Leave --quack or --shellfs out and the
parts that need them are skipped and reported as skipped. Needs Go once, to build the load generator.
"""

import argparse, http.client, json, os, pathlib, shutil, signal, socket, subprocess, sys, tempfile, threading, time

HERE = pathlib.Path(__file__).resolve().parent
TOKEN = "bench-token-0123456789"
PORT = 8100  # each server gets the next one: sockets in TIME_WAIT would block a different server on the same port


def note(experiment, case, **values):
    row = {"experiment": experiment, "case": case, **values}
    with open(args.out, "a") as f:
        f.write(json.dumps(row) + "\n")
    print(json.dumps(row), flush=True)


class Server:
    """A process we started; stop() ends only that process group."""

    def __init__(self, argv, port, stdin=None, env=None, log=None):
        self.log = open(log, "wb")
        self.port = port
        self.p = subprocess.Popen(
            argv, stdin=subprocess.PIPE if stdin else subprocess.DEVNULL, stdout=self.log, stderr=self.log,
            env={**os.environ, **(env or {})}, start_new_session=True)
        if stdin:
            self.p.stdin.write(stdin.encode())
            self.p.stdin.flush()  # stays open: the CLI exits at end of input
        for _ in range(300):
            if self.p.poll() is not None:
                break
            try:
                if port == 9494 or get(port, "/hello")[0] == 200:
                    if port != 9494:
                        return
                    socket.create_connection(("localhost", port), 1).close()
                    return
            except OSError:
                pass
            time.sleep(0.1)
        raise SystemExit(f"server on {port} did not start:\n" + pathlib.Path(log).read_text()[-3000:])

    def rss_mb(self):
        total = 0
        group = subprocess.run(["ps", "-o", "rss=", "-g", str(self.p.pid)], capture_output=True, text=True).stdout
        for v in group.split():
            total += int(v)
        return round(total / 1024)

    def stop(self, sig=signal.SIGTERM):
        if self.p.poll() is None:
            os.killpg(self.p.pid, sig)
            try:
                self.p.wait(10)
            except subprocess.TimeoutExpired:
                os.killpg(self.p.pid, signal.SIGKILL)
                self.p.wait()
        # quackapi listens with SO_REUSEPORT: a server that is still closing would share the next one's traffic.
        for _ in range(100):
            try:
                socket.create_connection(("localhost", self.port), 1).close()
            except OSError:
                return
            time.sleep(0.1)
        raise SystemExit(f"port {self.port} is still open after stop")


def get(port, path, method="GET", body=None, timeout=30):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        c.request(method, path, body, {"Content-Type": "application/json"} if body else {})
        r = c.getresponse()
        return r.status, r.read().decode(errors="replace")
    finally:
        c.close()


def load(path, port=None, c=32, d=3, rate=0, method="GET", body="", fresh=False):
    argv = [LOAD, "-c", str(c), "-d", f"{d}s", "-rate", str(rate), "-X", method, "-body", body]
    argv += (["-fresh"] if fresh else []) + [f"http://127.0.0.1:{port or PORT}{path}"]
    r = json.loads(subprocess.run(argv, capture_output=True, text=True, check=True).stdout)
    return {k: round(v, 2) if isinstance(v, float) else v for k, v in r.items()}


class PeakRss:
    def __init__(self, server):
        self.server, self.peak, self.go = server, 0, True

    def __enter__(self):
        def watch():
            while self.go:
                self.peak = max(self.peak, self.server.rss_mb())
                time.sleep(0.05)
        self.t = threading.Thread(target=watch)
        self.t.start()
        return self

    def __exit__(self, *_):
        self.go = False
        self.t.join()


def ext(name):
    if os.path.exists(name):
        return f"LOAD '{os.path.abspath(name)}';\n"
    if name == "shellfs":  # moved out of the community repository with DuckDB 2.0
        return ("SET allow_extension_repositories = 'allowed';\n"
                "CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm WITH PREFIX 'https://duckdb-extensions.query.farm';\n"
                "INSTALL shellfs FROM query_farm; LOAD shellfs FROM query_farm;\n")
    source = "" if name == "quack" else " FROM community"
    return f"INSTALL {name}{source}; LOAD {name};\n"


def quackapi(db, routes="routes.sql", extra="", serve="", shell=False, quack=False, more=None):
    port = next_port()
    sql = ext(args.quackapi) + (ext(args.quack) if quack else "") + (ext(args.shellfs) if shell else "")
    sql += extra + (HERE / routes).read_text() + ((HERE / "shell.sql").read_text() if shell else "")
    if more:
        sql += (HERE / more).read_text()
    # The log is off on both sides and the outbound client is not under test.
    sql += (f"\nFROM quackapi_serve({port}, access_log := false, http_client := 'httplib', "
            f"max_response_bytes := 268435456{serve});\n")
    return Server([args.duckdb, "-unsigned", "-no-agent", str(db)], port, sql, log=TMP / f"quackapi_{port}.log")


def next_port():
    global PORT
    PORT += 1
    return PORT


def fastapi(db, workers=1):
    port = next_port()
    env = {"BENCH_DB": str(db), "BENCH_RO": "1" if workers > 1 else "0"}
    return Server([args.python, "-m", "uvicorn", "fastapi_app:app", "--app-dir", str(HERE), "--port", str(port),
                   "--workers", str(workers), "--no-access-log", "--log-level", "warning"], port, env=env,
                  log=TMP / "fastapi.log")


def worker(db):
    sql = ext(args.quack) + f"CALL quack_serve('quack:localhost:9494', token = '{TOKEN}');\n"
    return Server([args.duckdb, "-unsigned", "-no-agent", str(db)], 9494, sql, log=TMP / "worker.log")


def stacks():
    yield "quackapi, 1 process", lambda: [quackapi(DB)]
    yield "fastapi, 1 process", lambda: [fastapi(DB)]
    yield f"fastapi, {CPUS} processes", lambda: [fastapi(DB, CPUS)]


def stop(servers):
    for s in servers:
        s.stop()


def exp_throughput():
    for name, start in stacks():
        servers = start()
        for path in ("/hello", "/items/{n}", "/rows?n=1000", "/agg"):
            for c in (1, 32):
                note("throughput", name, path=path, connections=c, **load(path, c=c))
        stop(servers)


def exp_isolation():
    """200 small reads a second, on a clock, while 4 clients run full scans without a pause."""
    shapes = [
        ("quackapi, 1 process", lambda: [quackapi(DB)]),
        ("quackapi, 1 process, threads := 1", lambda: [quackapi(DB, serve=", threads := 1")]),
        ("fastapi, 1 process", lambda: [fastapi(DB)]),
        (f"fastapi, {CPUS} processes", lambda: [fastapi(DB, CPUS)]),
    ]
    if args.quack:
        shapes.append(("quackapi front + DuckDB worker over Quack", lambda: [worker(DB), quackapi(DB2, "front.sql", quack=True)]))
        shapes.append(("same, worker limited to all cores but one",
                       lambda: [worker_threads(DB, max(1, CPUS - 1)), quackapi(DB2, "front.sql", quack=True)]))
    for name, start in shapes:
        servers = start()
        note("isolation", name, scans="off", **load("/items/{n}", rate=200, c=64, d=4))
        scan = {}
        t = threading.Thread(target=lambda: scan.update(load("/heavy", c=4, d=7)))
        t.start()
        time.sleep(1)
        small = load("/items/{n}", rate=200, c=64, d=4)
        t.join()
        note("isolation", name, scans="on", **small, scans_per_s=scan["ok_per_s"], scan_codes=scan["codes"])
        stop(servers)


def worker_threads(db, n):
    sql = ext(args.quack) + f"SET threads = {n};\nCALL quack_serve('quack:localhost:9494', token = '{TOKEN}');\n"
    return Server([args.duckdb, "-unsigned", "-no-agent", str(db)], 9494, sql, log=TMP / "worker.log")


def exp_memory():
    s = quackapi(DB, extra="SET memory_limit = '1GB';\nSET threads = 4;\n", serve=", query_timeout_ms := 60000")
    note("memory", "idle, memory_limit 1 GB", rss_mb=s.rss_mb())
    for path, c in (("/huge", 1), ("/huge", 4), ("/rows?n=100000", 1), ("/rows?n=100000", 32)):
        with PeakRss(s) as m:
            r = load(path, c=c, d=5)
        alive = s.p.poll() is None and get(PORT, "/hello")[0] == 200
        note("memory", f"{path} x{c}, memory_limit 1 GB", peak_rss_mb=m.peak, alive_after=alive, **r)
    status, body = get(PORT, "/huge", timeout=90)
    note("memory", "one /huge alone afterwards", status=status, body=body[:300])
    time.sleep(2)
    note("memory", "2 s after the load stopped", rss_mb=s.rss_mb())
    s.stop()


def exp_idle_connections():
    """Clients that hold a keep-alive connection and say nothing."""
    for settings, counts in (("", (0, 31, 32, 64)), (", worker_threads := 1024, keep_alive_timeout_sec := 2", (64, 256, 1000))):
        idle_connections(settings, counts)


def idle_connections(settings, counts):
    s = quackapi(DB, serve=settings)
    for held in counts:
        conns = []
        for _ in range(held):
            c = http.client.HTTPConnection("127.0.0.1", PORT, timeout=2)
            try:
                c.request("GET", "/hello")
                c.getresponse().read()
            except OSError:
                pass
            conns.append(c)
        t = time.time()
        try:
            status = get(PORT, "/hello", timeout=30)[0]
        except OSError as e:
            status = type(e).__name__
        note("idle connections", f"{held} idle{settings}", status=status, ms=round((time.time() - t) * 1000, 1))
        for c in conns:
            c.close()
        time.sleep(0.5)
    s.stop()


def exp_writes():
    for name, start in (("quackapi", lambda d: quackapi(d)), ("fastapi, 1 process", lambda d: fastapi(d))):
        db = TMP / "w.duckdb"
        shutil.copy(DB, db)
        s = start(db)
        for c in (1, 8, 32):
            note("writes", f"{name}: insert one row", connections=c,
                 **load("/writes", c=c, method="POST", body='{"id": {n}, "note": "x"}'))
        note("writes", f"{name}: update the same row", connections=8, **load("/bump/1", c=8, method="POST"))
        status, body = 0, ""
        for _ in range(400):
            status, body = get(PORT, "/bump/1", "POST")
            if status != 200:
                break
        s.stop()
        db.unlink()


def exp_deploy():
    """Replace a live route 100 times under load, then try a rolling restart."""
    s = quackapi(DB)
    r = {}
    t = threading.Thread(target=lambda: r.update(load("/items/{n}", c=16, d=4)))
    t.start()
    time.sleep(0.5)
    replaced = 0
    for i in range(100):
        body = json.dumps({"sql": f"CREATE OR REPLACE ROUTE item GET '/items/:id' AS SELECT id, name, {i} AS version FROM items WHERE id = $id::INTEGER"})
        replaced += get(PORT, "/sql", "POST", body)[0] == 200
    t.join()
    note("deploy", "100 CREATE OR REPLACE ROUTE under load", replaced=replaced, **r)
    # A handler that does not parse or bind must leave the old one serving.
    bad = get(PORT, "/sql", "POST", json.dumps({"sql": "CREATE OR REPLACE ROUTE item GET '/items/:id' AS SELECT nope FROM items"}))
    note("deploy", "replace with a handler naming a missing column", status=bad[0], reply=bad[1][:200], still_serving=get(PORT, "/items/5"))
    p = subprocess.run([args.duckdb, "-no-agent", "-c", "SELECT 1", str(DB)], capture_output=True, text=True)
    note("deploy", "second process opens the same file", ok=p.returncode == 0, error=p.stderr.strip()[:160])
    # Schema change under a live route.
    get(PORT, "/sql", "POST", json.dumps({"sql": "CREATE TABLE d(id INTEGER, old_name VARCHAR); INSERT INTO d VALUES (1, 'x'); CREATE ROUTE d GET '/d' AS SELECT id, old_name FROM d"}))
    before = get(PORT, "/d")
    alter = get(PORT, "/sql", "POST", json.dumps({"sql": "ALTER TABLE d RENAME old_name TO new_name"}))
    note("deploy", "rename a column a live route reads", before=before, alter_status=alter[0], after=get(PORT, "/d"))
    get(PORT, "/sql", "POST", json.dumps({"sql": "DROP TABLE d"}))
    s.stop()


def exp_crash():
    if not args.quack:
        return note("crash", "front + worker", skipped="no quack extension")
    w, f = worker(DB), quackapi(DB2, "front.sql", quack=True)
    note("crash", "before", agg=get(PORT, "/agg")[0], item=get(PORT, "/items/5")[0])
    w.stop(signal.SIGKILL)
    t = time.time()
    status, body = get(PORT, "/agg")
    note("crash", "worker killed", agg=status, agg_ms=round((time.time() - t) * 1000), agg_body=body[:200], item=get(PORT, "/items/5")[0])
    w = worker(DB)
    note("crash", "worker restarted, front untouched", agg=get(PORT, "/agg")[0])
    for path in ("/agg", "/heavy"):
        note("crash", f"cost of the hop: {path} through the front", **load(path, c=1))
    stop([f, w])
    s = quackapi(DB)
    for path in ("/agg", "/heavy"):
        note("crash", f"cost of the hop: {path} in one process", **load(path, c=1))
    s.stop()


def exp_shell():
    if not args.shellfs:
        return note("shell", "shellfs routes", skipped="no shellfs extension")
    s = quackapi(DB, shell=True, serve=", query_timeout_ms := 1000")
    if get(PORT, "/sh/echo")[0] != 200:
        s.stop()
        return note("shell", "shellfs routes", failed=(TMP / f"quackapi_{PORT}.log").read_text()[:1500])
    for path in ("/hello", "/sh/echo", "/sh/python"):
        for c in (1, 32):
            note("shell", path, connections=c, **load(path, c=c))
    t = time.time()
    status, _ = get(PORT, "/sh/sleep")
    note("shell", "5 s command, 1 s query timeout", status=status, seconds=round(time.time() - t, 2))
    r = {}
    t = threading.Thread(target=lambda: r.update(load("/sh/sleep", c=32, d=1)))
    t.start()
    time.sleep(0.5)
    t0 = time.time()
    status = get(PORT, "/hello")[0]
    note("shell", "/hello while 32 slow commands hold every worker", status=status, seconds=round(time.time() - t0, 2))
    t.join()
    note("shell", "request value pasted into a command", reply=get(PORT, "/sh/unsafe/x%3B%20id%20-un"))
    s.stop()
    lock = "SET enable_external_access = false;\nSET lock_configuration = true;\n"
    try:
        s = quackapi(DB, shell=True, serve="); " + lock + "SELECT ('locked'")
        note("shell", "after enable_external_access = false", hello=get(PORT, "/hello")[0], item=get(PORT, "/items/5")[0], sh=get(PORT, "/sh/echo"))
        s.stop()
    except SystemExit as e:
        note("shell", "after enable_external_access = false", failed=str(e)[-300:])


def exp_compose():
    """One SQL statement that calls APIs, runs shell and Python, creates tables and changes files."""
    if not args.shellfs:
        return note("compose", "one statement", skipped="no shellfs extension")
    api = subprocess.Popen([sys.executable, str(HERE / "compose/mock_api.py"), "8650"])
    shutil.copy(HERE / "compose/count_lines.py", "/tmp/count_lines.py")
    blocks = [b.strip().split("\n", 1) for b in (HERE / "compose/blocks.sql").read_text().split("-- ")[1:]]
    for threads in (4, 16):
        s = quackapi(DB, extra=f"SET threads = {threads};\n", shell=True, more="compose/quackapi.sql")
        for _ in range(3):
            t = time.time()
            status, body = get(PORT, "/program")
            note("compose", "one statement: 10 APIs of 0.3 s, 10 transactions, 10 files, chmod, Python",
                 threads=threads, status=status, seconds=round(time.time() - t, 2), reply=body[:900])
        for case, sql in blocks:
            t = time.time()
            status, body = get(PORT, "/sql", "POST", json.dumps({"sql": sql}), timeout=60)
            note("compose", case, threads=threads, status=status, seconds=round(time.time() - t, 3), reply=body[:300])
        s.stop()
    api.kill()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--duckdb", default="duckdb")
    ap.add_argument("--quackapi", default="quackapi")
    ap.add_argument("--quack")
    ap.add_argument("--shellfs")
    ap.add_argument("--python", default=sys.executable)
    ap.add_argument("--only", nargs="*")
    ap.add_argument("--out", default="results.jsonl")
    args = ap.parse_args()
    pathlib.Path(args.out).unlink(missing_ok=True)
    CPUS = os.cpu_count()
    TMP = pathlib.Path(tempfile.mkdtemp(prefix="quackapi-arch-"))
    LOAD, DB, DB2 = str(TMP / "load"), TMP / "bench.duckdb", TMP / "front.duckdb"
    subprocess.run(["go", "build", "-o", LOAD, str(HERE / "load.go")], check=True)
    subprocess.run([args.duckdb, "-no-agent", str(DB)], input=(HERE / "data.sql").read_text(), text=True, check=True, stdout=subprocess.DEVNULL)
    subprocess.run([args.duckdb, "-no-agent", str(DB2)], text=True, check=True, stdout=subprocess.DEVNULL,
                   input=f"ATTACH '{DB}' AS b (READ_ONLY); CREATE TABLE items(id INTEGER PRIMARY KEY, name VARCHAR, price DECIMAL(10,2), updated_at TIMESTAMP); INSERT INTO items FROM b.items;")
    version = subprocess.run([args.duckdb, "-no-agent", "-csv", "-noheader", "-c", "SELECT version()"], capture_output=True, text=True).stdout.strip()
    note("machine", "environment", cpus=CPUS, duckdb=version, ram_gb=round(os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / 1e9))
    todo = {k[4:]: v for k, v in list(globals().items()) if k.startswith("exp_")}
    for name, run in todo.items():
        if not args.only or name in args.only:
            run()
    shutil.rmtree(TMP)
