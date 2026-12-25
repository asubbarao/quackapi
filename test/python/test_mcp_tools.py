"""What /mcp does on a real connection: browser origins, preflight, and one log record per request.

The protocol itself is covered in process by test/sql/quackapi_mcp.test.

Usage: python test/python/test_mcp_tools.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import http.client
import json
import socket
import subprocess
import sys
import time
from contextlib import contextmanager
from pathlib import Path

APP = "https://app.example"


@contextmanager
def server(binary, extension, cors_origins):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    sql = f"""
LOAD '{extension}';
CREATE TABLE hits (n INTEGER);
CREATE ROUTE hit POST '/hit' MCP TOOL 'Add a hit' AS INSERT INTO hits VALUES ($n::INTEGER) RETURNING n;
CREATE ROUTE hits GET '/hits' AS SELECT count(*) AS n FROM hits;
CREATE ROUTE log GET '/log' AS SELECT route_name, method, path, client_ip FROM quackapi_requests() ORDER BY received_at;
SELECT * FROM quackapi_serve({port}, cors_origins := '{cors_origins}', access_log := false,
                             http_client := 'httplib', block := true);
"""
    process = subprocess.Popen(
        [binary, "-unsigned", "-c", sql], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True
    )
    try:
        deadline = time.monotonic() + 20
        while True:
            try:
                request(port, "GET", "/health")
                break
            except OSError:
                if process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"server did not start: {process.stderr.read() if process.poll() else ''}")
                time.sleep(0.05)
        yield port
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def request(port, method, path, body=None, headers=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        connection.request(method, path, body, headers or {})
        response = connection.getresponse()
        return response.status, dict(response.getheaders()), response.read().decode()
    finally:
        connection.close()


def call_hit(port, n, **headers):
    body = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "hit", "arguments": {"n": n}}}
    return request(port, "POST", "/mcp", json.dumps(body), {"Content-Type": "application/json", **headers})


def main():
    binary, extension = sys.argv[1], Path(sys.argv[2]).resolve()

    with server(binary, extension, APP) as port:
        status, headers, body = call_hit(port, 1)
        assert status == 200 and json.loads(body)["result"]["content"][0]["text"] == '[{"n":1}]', body
        assert "Access-Control-Allow-Origin" not in headers, headers

        status, headers, body = call_hit(port, 2, Origin=APP)
        assert status == 200 and headers["Access-Control-Allow-Origin"] == APP, (status, headers)
        preflight = {"Origin": APP, "Access-Control-Request-Method": "POST"}
        status, headers, _ = request(port, "OPTIONS", "/mcp", headers=preflight)
        assert status == 204 and headers["Access-Control-Allow-Origin"] == APP, (status, headers)

        for origin in ("https://evil.example", f"http://127.0.0.1:{port}", "null", "*"):
            assert call_hit(port, 3, Origin=origin)[0] == 403, origin
            assert request(port, "OPTIONS", "/mcp", headers={**preflight, "Origin": origin})[0] == 403, origin
        assert json.loads(request(port, "GET", "/hits")[2]) == [{"n": 2}], "a refused call still ran"

        log = json.loads(request(port, "GET", "/log")[2])
        calls = [entry for entry in log if entry["route_name"] in ("hit", "mcp")]
        # Two calls logged as their route, then the preflight and the eight refusals logged as mcp.
        assert [entry["route_name"] for entry in calls] == ["hit"] * 2 + ["mcp"] * 9, calls
        assert calls[0] == {"route_name": "hit", "method": "POST", "path": "/hit", "client_ip": "127.0.0.1"}, calls[0]

    # A wildcard lets any page read ordinary routes. It does not let one call tools.
    with server(binary, extension, "*") as port:
        assert call_hit(port, 1, Origin=APP)[0] == 403
        assert call_hit(port, 1)[0] == 200

        # The answer names the version that was asked for, and is UTF-8 even when the header was not.
        status, _, body = call_hit(port, 1, **{"MCP-Protocol-Version": "2025\xff"})
        assert status == 400 and json.loads(body)["error"]["code"] == -32022, (status, body)

    print("ok")


if __name__ == "__main__":
    main()
