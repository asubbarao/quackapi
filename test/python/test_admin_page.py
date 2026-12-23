"""Check who the admin page lets in, that it shows what the server does, and that only it can cancel a request.

Usage: python test/python/test_admin_page.py DUCKDB_BINARY QUACKAPI_EXTENSION

What the page draws in a browser is checked by test_admin_page_browser.py.
"""

import base64
import hashlib
import hmac
import json
import re
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from test_live_requests import SLOW, Request, Shell, check

PORT = 29371  # Request, from test_live_requests, calls this port.
QUIET_PORT = 29374
KEY = "admin-key-for-this-test"
# Keys of the same scheme, without the scope: one has none, the other has only names that contain it.
CUSTOMER_KEY = "customer-key-for-this-test"
READER_KEY = "reader-key-for-this-test"
SECRET = "secret-for-this-test"
HOSTILE = "/%3Cimg%20src=x%20onerror=alert(1)%3E?q=%3C/script%3E"


def call(method, path, headers=None, body=None, port=PORT):
    """The answer's status, headers and text."""
    request = urllib.request.Request(
        f"http://127.0.0.1:{port}{path}", method=method, headers=headers or {}, data=body and body.encode()
    )
    try:
        with urllib.request.urlopen(request, timeout=20) as response:
            return response.status, response.headers, response.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.headers, error.read().decode()


def bearer(credential):
    return {"Authorization": f"Bearer {credential}"}


def token(claims):
    def part(data):
        return base64.urlsafe_b64encode(data).rstrip(b"=")

    text = part(b'{"alg":"HS256","typ":"JWT"}') + b"." + part(json.dumps(claims).encode())
    return (text + b"." + part(hmac.new(SECRET.encode(), text, hashlib.sha256).digest())).decode()


def cancel(request_id, **changes):
    """Cancel as the page does, except for `changes` to the headers; None leaves one out."""
    headers = {
        "Content-Type": "application/json",
        "Origin": f"http://127.0.0.1:{PORT}",
        "Sec-Fetch-Site": "same-origin",
        **bearer(KEY),
    }
    headers.update({name.replace("_", "-"): value for name, value in changes.items()})
    headers = {name: value for name, value in headers.items() if value is not None}
    status, _, text = call("POST", "/quackapi/admin/cancel", headers, json.dumps({"request_id": request_id}))
    return status, json.loads(text)


def snapshot(credential=KEY, port=PORT, after=0):
    status, headers, text = call("GET", f"/quackapi/admin/data?after={after}", bearer(credential), port=port)
    check(status == 200, f"The numbers were refused: {status} {text}")
    check("no-store" in headers["Cache-Control"], "The numbers may be kept by a cache")
    return json.loads(text)


def check_closed_without_auth(shell):
    shell.query(f"SELECT * FROM quackapi_serve({QUIET_PORT}, access_log := false)")
    for method, path in [("GET", ""), ("GET", "/data"), ("POST", "/cancel")]:
        status, _, text = call(method, "/quackapi/admin" + path, bearer(KEY), port=QUIET_PORT)
        check(status == 404, f"Without admin_auth, {method} {path} answered {status}: {text}")
    shell.query(f"SELECT * FROM quackapi_stop({QUIET_PORT})")


def check_page():
    status, headers, page = call("GET", "/quackapi/admin")
    check(status == 200 and headers["Content-Type"].startswith("text/html"), f"No page: {status}")
    policy = headers["Content-Security-Policy"]
    for tag, directive in [("style", "style-src"), ("script", "script-src")]:
        source = re.search(f"<{tag}>(.*?)</{tag}>", page, re.S).group(1)
        digest = base64.b64encode(hashlib.sha256(source.encode()).digest()).decode()
        check(f"{directive} 'sha256-{digest}';" in policy, f"The policy does not allow the page's own {tag}")
    for part in ["default-src 'none'", "connect-src 'self'", "frame-ancestors 'none'", "trusted-types 'none'"]:
        check(part in policy, f"The policy lacks {part}")
    check("unsafe" not in policy, "The policy allows unsafe sources")
    outside = [
        address for address in re.findall(r"(?:https?:)?//[\w.-]+\.\w+[^\s'\"]*", page) if "www.w3.org" not in address
    ]
    check(not outside, f"The page names other sites: {outside}")
    check(headers["X-Frame-Options"] == "DENY" and headers["X-Content-Type-Options"] == "nosniff", "Headers missing")


def check_who_gets_in():
    for headers in [{}, bearer("wrong"), {"X-API-Key": "wrong"}, bearer("")]:
        status, answer, text = call("GET", "/quackapi/admin/data", headers)
        check(status == 401 and "servers" not in text, f"{headers} got {status}: {text}")
        check(answer["Access-Control-Allow-Origin"] is None, "Another site may read the refusal")
    for key in [CUSTOMER_KEY, READER_KEY]:
        status, _, text = call("GET", "/quackapi/admin/data", bearer(key))
        check(status == 403 and "servers" not in text, f"A customer's key got {status}: {text}")
        check(cancel("none", Authorization=f"Bearer {key}")[0] == 403, "A customer's key could cancel")
    other_site = {**bearer(KEY), "Origin": "https://app.example"}
    status, answer, _ = call("GET", "/quackapi/admin/data", other_site)
    check(answer["Access-Control-Allow-Origin"] is None, "cors_origins opened the admin page to another site")
    check(call("OPTIONS", "/quackapi/admin/data", other_site)[0] == 405, "A preflight was allowed")
    for method, path in [("POST", "/data"), ("GET", "/cancel"), ("DELETE", "")]:
        check(call(method, "/quackapi/admin" + path, bearer(KEY))[0] == 405, f"{method} {path} was not refused")


def check_numbers(shell):
    for path in ["/hello/1", "/hello/2", "/hello/x", "/broken", HOSTILE]:
        call("GET", path)
    data = snapshot()
    server = data["servers"][0]
    check((server["port"], server["workers"], server["busy"]) == (PORT, 4, 1), f"Wrong server: {server}")
    routes = {route["name"]: route for route in data["routes"]}
    hello = routes["hello"]
    check((hello["requests"], hello["client_errors"], hello["server_errors"]) == (3, 1, 0), f"Wrong counts: {hello}")
    check(hello["method"] == "GET" and hello["p99_ms"] > 0 and "$id" in hello["sql"], f"Incomplete route: {hello}")
    check(routes["broken"]["server_errors"] == 1, f"The failure is not counted: {routes['broken']}")
    check(routes["unused"]["requests"] == 0, "A route nobody called is missing")
    check(not any("admin" in str(route["path"]) for route in data["routes"]), "The page lists itself as a route")
    paths = [request["path"] for request in data["requests"]]
    check(any("<img" in path for path in paths), f"The hostile path is missing: {paths}")
    check(not any(path.startswith("/quackapi/admin") for path in paths), "The page lists its own requests")
    failed = next(request for request in data["requests"] if request["path"] == "/broken")
    check(failed["status"] == 500, f"The failed request is wrong: {failed}")
    check(data["queues"] == [{"name": "mail", "depth": 1, "in_flight": 0, "dead": 0}], f"Queues: {data['queues']}")
    check(KEY not in json.dumps(data), "The credential is shown")
    done = next(request for request in data["requests"] if request["path"] == "/hello/2")
    check(len(done["stages"]) == 9, f"Not every stage is there: {done}")
    spent = sum(stage or 0 for stage in done["stages"])
    check(abs(spent - done["duration_ms"]) < 0.01 + done["duration_ms"] * 0.01, f"The stages do not add up: {done}")

    # From the last one it saw, the page gets only what is new, and always a later number than its own.
    call("GET", "/hello/3")
    news = snapshot(after=data["seq"])
    check([request["path"] for request in news["requests"]] == ["/hello/3"], f"Not only the new one: {news}")
    quiet = snapshot(after=news["seq"])
    check(quiet["requests"] is None and quiet["seq"] > news["seq"], f"A quiet server answered {quiet['requests']}")
    paths = {request["path"] for request in snapshot(after="x;y")["requests"]}
    check({"/hello/1", "/hello/3"} <= paths, f"A broken number was not read as the start: {paths}")


def check_cancel(shell):
    request = Request("/slow", "slow-1")
    shell.until(
        "SELECT stage FROM quackapi_active_requests() WHERE request_id = 'slow-1' AND stage = 'query'",
        lambda rows: len(rows) == 1,
        "The slow request did not start",
    )
    running = [item for item in snapshot()["running"] if item["request_id"] == "slow-1"]
    check(len(running) == 1 and running[0]["path"] == "/slow" and running[0]["sql"], f"Not listed: {running}")

    refused = [
        ({"Origin": "https://evil.example"}, 403),
        ({"Origin": f"http://127.0.0.1:{PORT + 1}"}, 403),
        ({"Origin": "https://app.example"}, 403),  # allowed by cors_origins, which is about the API
        ({"Origin": "null"}, 403),
        ({"Origin": None}, 403),
        ({"Sec_Fetch_Site": "cross-site"}, 403),
        ({"Sec_Fetch_Site": "same-site"}, 403),
        ({"Authorization": None}, 401),
        ({"Authorization": "Bearer wrong"}, 401),
        ({"Content_Type": "text/plain"}, 415),
    ]
    for changes, expected in refused:
        status, text = cancel("slow-1", **changes)
        check(status == expected, f"{changes} got {status} instead of {expected}: {text}")
    check(cancel(None)[0] == 422, "A cancel without an ID was accepted")
    check(cancel("unknown") == (200, {"cancelled": False}), "An unknown ID was cancelled")
    check(any(item["request_id"] == "slow-1" for item in snapshot()["running"]), "A refused cancel stopped it")

    check(cancel("slow-1") == (200, {"cancelled": True}), "The page could not cancel")
    check(request.answer()[0] == 503, "The cancelled request was not told so")


def check_cookie(shell):
    """A scheme with a cookie, as CREATE LOGIN uses, needs no form, and a cookie alone cannot cancel from elsewhere."""
    shell.query(f"CREATE AUTH session AS JWT (SECRET '{SECRET}', COOKIE 'session')")
    shell.query(
        f"SELECT * FROM quackapi_serve({QUIET_PORT}, access_log := false, admin_auth := 'session', "
        "admin_claim := 'sub=alice')"
    )
    here = f"http://127.0.0.1:{QUIET_PORT}"
    cookie = {"Cookie": f"session={token({'sub': 'alice', 'exp': int(time.time()) + 60})}"}
    check(call("GET", "/quackapi/admin/data", cookie, port=QUIET_PORT)[0] == 200, "The cookie did not open the page")
    for origin, expected in [(here, 200), ("https://evil.example", 403), (None, 403)]:
        headers = {**cookie, "Content-Type": "application/json", **({"Origin": origin} if origin else {})}
        status, _, _ = call("POST", "/quackapi/admin/cancel", headers, '{"request_id": "none"}', port=QUIET_PORT)
        check(status == expected, f"A cookie from {origin} got {status}")
    shell.query(f"SELECT * FROM quackapi_stop({QUIET_PORT})")


def check_claims(shell):
    """A second server for administrators sees the first one, and lets in only tokens with the claim."""
    now = int(time.time())
    shell.query(f"CREATE AUTH staff AS JWT (SECRET '{SECRET}')")
    shell.query(
        f"SELECT * FROM quackapi_serve({QUIET_PORT}, access_log := false, admin_auth := 'staff', "
        "admin_claim := 'groups=admins')"
    )

    def status(claims):
        return call("GET", "/quackapi/admin/data", bearer(token({"exp": now + 60, **claims})), port=QUIET_PORT)[0]

    check(status({"groups": "admins"}) == 200, "The claim did not let its owner in")
    check(status({"groups": ["users", "admins"]}) == 200, "A list with the claim's value did not let its owner in")
    check(status({"groups": ["users"]}) == 403, "A list without the claim's value let its owner in")
    check(status({"groups": "administrators"}) == 403, "A longer value let its owner in")
    check(status({"groups": "[admins"}) == 403, "Broken JSON let its owner in")
    check(status({"scope": "admins", "groups": "users"}) == 403, "A scope passed for a group")
    check(status({"sub": "admins"}) == 403, "Another claim let its owner in")
    check(status({"groups": "admins", "exp": now - 60}) == 401, "An expired token was accepted")
    ports = [server["port"] for server in snapshot(token({"groups": "admins"}), QUIET_PORT)["servers"]]
    check(ports == [PORT, QUIET_PORT], f"One admin page does not show every server: {ports}")

    shell.query("DROP AUTH staff")
    check(status({"groups": "admins"}) == 403, "The page stayed open after its scheme was dropped")
    shell.query(f"SELECT * FROM quackapi_stop({QUIET_PORT})")


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    shell = Shell(str(Path(sys.argv[1]).resolve()))
    try:
        shell.query(f"LOAD '{extension}'")
        shell.query("CREATE AUTH admins AS API_KEY")
        shell.query(f"FROM quackapi_add_api_key('admins', '{KEY}', 'alice', scopes := ['orders:read', 'admin'])")
        shell.query(f"FROM quackapi_add_api_key('admins', '{CUSTOMER_KEY}', 'bob')")
        shell.query(
            f"FROM quackapi_add_api_key('admins', '{READER_KEY}', 'admin', scopes := ['orders:admin', 'administer'])"
        )
        shell.query("CREATE ROUTE hello GET '/hello/:id' AS SELECT $id::INTEGER AS id")
        shell.query("CREATE ROUTE broken GET '/broken' AS SELECT error('It broke') AS problem")
        shell.query("CREATE ROUTE unused GET '/unused' AS SELECT 1 AS n")
        shell.query(f"CREATE ROUTE slow GET '/slow' AS {SLOW}")
        shell.query("CREATE QUEUE mail")
        shell.query("SELECT quackapi_enqueue('mail', '{}')")
        check_closed_without_auth(shell)
        shell.query(
            f"SELECT * FROM quackapi_serve({PORT}, access_log := false, worker_threads := 4, admin_auth := 'admins', admin_claim := 'scope=admin', "
            "cors_origins := 'https://app.example')"
        )
        check(shell.query(f"FROM quackapi_wait({PORT}, 10000)")[0]["ready"], "The server did not become ready")
        check_page()
        check_who_gets_in()
        check_numbers(shell)
        check_cancel(shell)
        check_claims(shell)
        check_cookie(shell)
    finally:
        shell.process.kill()
    print("Passed: sign-in, claims, numbers, cancelling, and requests from other sites")


if __name__ == "__main__":
    main()
