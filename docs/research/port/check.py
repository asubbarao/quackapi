"""One black-box check for both servers: same requests, print what each answers.

Usage: python3 check.py http://127.0.0.1:8000 API_KEY [--skip-shell]
"""
import json
import sys
import time
import urllib.error
import urllib.request

BASE, KEY = sys.argv[1], sys.argv[2]
SKIP_SHELL = "--skip-shell" in sys.argv
failures = 0


def call(method, path, body=None, key=KEY, raw=None):
    headers = {"Content-Type": "application/json"}
    if key:
        headers["X-API-Key"] = key
    data = raw if raw is not None else None if body is None else json.dumps(body).encode()
    request = urllib.request.Request(BASE + path, method=method, data=data, headers=headers)
    try:
        with urllib.request.urlopen(request) as response:
            return response.status, response.read().decode(), dict(response.headers)
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode(), dict(error.headers)


def check(name, want, method, path, body=None, **kwargs):
    global failures
    status, text, headers = call(method, path, body, **kwargs)
    mark = "ok  " if status == want else "DIFF"
    failures += status != want
    print(f"{mark} {name}: {method} {path} -> {status} (want {want}) {text[:400]}")
    try:
        return json.loads(text) if text else None
    except ValueError:
        return text


first = check("create", 201, "POST", "/tickets",
              {"title": "Printer crash", "priority": "high", "tags": ["hw", "office"], "estimate_hours": 2.5})
check("create defaults", 201, "POST", "/tickets", {"title": "Is the VPN down?"})
check("no key", 401, "POST", "/tickets", {"title": "No key here"}, key=None)
check("wrong key", 401, "GET", "/tickets", key="nope")
check("four bad fields", 422, "POST", "/tickets",
      {"title": "x", "priority": "urgent", "tags": "zzz", "estimate_hours": 0})
check("missing title", 422, "POST", "/tickets", {"priority": "low"})
check("number as title", 422, "POST", "/tickets", {"title": 12345})
check("numbers as tags", 422, "POST", "/tickets", {"title": "Mixed tags", "tags": [1, {"a": 2}]})
check("unknown field", 201, "POST", "/tickets", {"title": "Extra field", "colour": "red"})
check("broken json", 422, "POST", "/tickets", raw=b"{not json")
check("list", 200, "GET", "/tickets?status=open&limit=2")
check("list bad status", 422, "GET", "/tickets?status=nope")
check("list limit too big", 422, "GET", "/tickets?limit=1000")
check("list limit not a number", 422, "GET", "/tickets?limit=ten")
check("get", 200, "GET", f"/tickets/{first['id']}")
check("get missing", 404, "GET", "/tickets/999999")
check("get bad id", 422, "GET", "/tickets/abc")
check("patch", 200, "PATCH", f"/tickets/{first['id']}", {"status": "in_progress"})
check("patch bad status", 422, "PATCH", f"/tickets/{first['id']}", {"status": "weird"})
check("patch missing", 404, "PATCH", "/tickets/999999", {"status": "closed"})
check("wrong method", 405, "PUT", "/tickets")
check("unknown path", 404, "GET", "/nothing")

job = check("export start", 202, "POST", "/exports", {"priority": "high"})
check("export bad priority", 422, "POST", "/exports", {"priority": "urgent"})
for _ in range(20):
    time.sleep(0.5)
    status, text, _ = call("GET", f"/exports/{job['id']}")
    if json.loads(text).get("status") == "done":
        break
check("export done", 200, "GET", f"/exports/{job['id']}")
check("export missing", 404, "GET", "/exports/999999")

if not SKIP_SHELL:
    check("classify", 200, "POST", f"/tickets/{first['id']}/classify")
    quoted = check("create with shell characters", 201, "POST", "/tickets", {"title": "it's $(id) `whoami`; echo ?"})
    check("classify shell characters", 200, "POST", f"/tickets/{quoted['id']}/classify")
    check("classify missing", 404, "POST", "/tickets/999999/classify")

doomed = check("create to delete", 201, "POST", "/tickets", {"title": "Delete me"})
check("delete", 204, "DELETE", f"/tickets/{doomed['id']}")
check("delete again", 404, "DELETE", f"/tickets/{doomed['id']}")

status, text, headers = call("GET", "/tickets?limit=1")
print("request id header:", headers.get("X-Request-Id") or headers.get("x-request-id"))
status, text, _ = call("GET", "/openapi.json", key=None)
try:
    spec = json.loads(text)
    print("openapi:", status, "paths:", sorted(spec["paths"]))
except ValueError as error:
    print("openapi: NOT VALID JSON:", error)
print(f"{failures} answers differ from the expected status")
