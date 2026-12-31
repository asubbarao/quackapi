"""Starts examples/browser-timing and plays the browser's part: ask, read Server-Timing, send the timings back.

Usage: test_example_browser_timing.py <duckdb binary> [<quackapi extension>]

What a real browser measures is not covered here; the README shows a run with Chromium.
"""

import re
import signal
import subprocess
import sys
import tempfile

import test_examples
from test_examples import App, Checks, use_binaries

check = Checks()


def request_id(answer):
    return re.fullmatch(r'request;desc="([^"]+)";dur=[\d.]+(, sql;dur=[\d.]+)?', answer.headers["Server-Timing"])[1]


def timing(request, **parts):
    parts = {"queued_ms": 10, "waiting_ms": 5000, "download_ms": 40, **parts}
    total = parts["queued_ms"] + parts["waiting_ms"] + parts["download_ms"]
    return {"request_id": request, "total_ms": total, "bytes": 300, "protocol": "http/1.1", **parts}


def rows(app, sql):
    ran = subprocess.run(
        [*test_examples.SHELL, "-readonly", "-csv", "-noheader", str(app.database), "-c", sql],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert ran.returncode == 0, ran.stderr
    return ran.stdout.splitlines()


def send(app, *timings):
    return app.call("POST", "/browser-timings", {"page": "/static/index.html", "timings": list(timings)}).status


if __name__ == "__main__":
    use_binaries(sys.argv)
    with tempfile.TemporaryDirectory() as folder:
        app = App("browser-timing", folder, {}, "PORT").start()
        try:
            page = app.call("GET", "/static/index.html")
            check("the page loads the script", "/static/timings.js" in page.text, True)
            check("a file has a request ID", bool(request_id(page)), True)
            check("the script is there", "sendBeacon" in app.call("GET", "/static/timings.js").text, True)

            order, report = app.call("GET", "/orders/12"), app.call("GET", "/report")
            missing = app.call("GET", "/orders/999999999")
            check("the header matches X-Request-ID", request_id(order), order.headers["X-Request-ID"])
            check("a 404 has one too", (missing.status, bool(request_id(missing))), (404, True))

            check("timings are taken", send(app, timing(request_id(order)), timing(request_id(report))), 204)
            check("a repeat is taken", send(app, timing(request_id(order), waiting_ms=1)), 204)
            check("a made-up request is taken", send(app, timing("made-up")), 204)
            # The server took longer than the browser waited: the answer was sent while its query still ran.
            check("a streamed answer is taken", send(app, timing(request_id(missing), waiting_ms=0)), 204)
            check("other bodies are refused", app.call("POST", "/browser-timings", {"timings": "x"}).status, 422)
        finally:
            app.stop(signal.SIGINT)
        check(
            "one row for each real request",
            rows(app, "SELECT route, path, status, waiting_ms FROM browser_timings ORDER BY route, status"),
            ["order_get,/orders/12,200,5000.0", "order_get,/orders/999999999,404,0.0", "report,/report,200,5000.0"],
        )
        check(
            "the parts add up to the wait, and none is negative",
            rows(
                app,
                "SELECT DISTINCT round(sum(ms), 6) = max(total_ms), min(ms) >= 0, count(ms) FROM request_waits GROUP BY request_id",
            ),
            ["true,true,5"],
        )
        check(
            "the server's own time is not counted as network",
            rows(
                app,
                "SELECT bool_and(sql_ms > 0 AND sql_ms <= server_ms AND ms = waiting_ms - server_ms)"
                " FROM request_waits JOIN browser_timings USING (request_id) WHERE part = 'network' AND status = 200",
            ),
            ["true"],
        )
        check(
            "metrics",
            rows(
                app,
                "SELECT count(value), count(DISTINCT labels) FROM browser_metrics JOIN browser_metric_kinds USING (name)",
            ),
            ["15,15"],
        )
        check.finish("examples/browser-timing", app.log)
