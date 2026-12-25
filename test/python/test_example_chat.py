"""Starts examples/chat on a new database and checks every feature over HTTP, and the commands in its README.md.

Usage: test_example_chat.py <duckdb binary> [<quackapi extension>]

The pages need the extension tera from Query.Farm. Only when that can't be installed, the test says so and is skipped;
with QUACKAPI_NETWORK_TESTS set, as on GitHub, it fails instead.
"""

import base64
import hashlib
import http.client
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import urllib.parse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import test_examples
from test_examples import App, Checks, check_curls, use_binaries

HTML = "text/html,application/xhtml+xml"
ENVIRONMENT = {"CHAT_SECRET": "only-for-this-test-" * 3}
check = Checks()


def call(method, path, body=None, token=None, form=None, headers=None):
    return chat.call(method, path, body, token, headers, form)


class Refused(Exception):
    def __init__(self, status, body):
        super().__init__(f"{status} {body}")
        self.status, self.body = status, body


class WebSocket:
    def __init__(self, path, headers=None, timeout=5):
        self.sock = socket.create_connection(("127.0.0.1", chat.port), timeout=timeout)
        self.buf, self.close_code, self.close_reason = b"", None, None
        key = base64.b64encode(os.urandom(16)).decode()
        lines = [
            f"GET {path} HTTP/1.1",
            f"Host: 127.0.0.1:{chat.port}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
        ]
        lines += [f"{k}: {v}" for k, v in (headers or {}).items()]
        self.sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())
        while b"\r\n\r\n" not in self.buf:
            self._fill()
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        rows = head.decode().split("\r\n")
        status = int(rows[0].split()[1])
        answer = {k.lower(): v.strip() for k, v in (r.split(":", 1) for r in rows[1:])}
        if status != 101:
            while len(self.buf) < int(answer.get("content-length", 0)):
                self._fill()
            self.sock.close()
            raise Refused(status, self.buf.decode())
        want = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        assert answer["sec-websocket-accept"] == want, answer

    def _fill(self):
        data = self.sock.recv(65536)
        if not data:
            raise ConnectionError("closed")
        self.buf += data

    def _take(self, n):
        while len(self.buf) < n:
            self._fill()
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _send(self, op, data):
        mask = os.urandom(4)
        size = bytes([0x80 | len(data)]) if len(data) < 126 else bytes([0x80 | 126]) + struct.pack("!H", len(data))
        self.sock.sendall(bytes([0x80 | op]) + size + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def send(self, text):
        self._send(1, text.encode())

    def recv(self):
        """The next JSON message, or None once the server has closed."""
        text = b""
        while True:
            a, b = self._take(2)
            assert not b & 0x80, "a server must not mask"
            size = b & 0x7F
            if size == 126:
                size = struct.unpack("!H", self._take(2))[0]
            elif size == 127:
                size = struct.unpack("!Q", self._take(8))[0]
            data, op = self._take(size), a & 0xF
            if op == 9:
                self._send(10, data)
            elif op == 8:
                self.close_code = struct.unpack("!H", data[:2])[0] if data else 1005
                self.close_reason = data[2:].decode()
                self._send(8, data[:2])
                self.sock.close()
                return None
            elif op in (0, 1, 2):
                text += data
                if a & 0x80:
                    return json.loads(text)

    def close(self):
        try:
            self._send(8, struct.pack("!H", 1000))
        except OSError:
            pass
        self.sock.close()


class Browser:
    """Keeps a cookie and sends an Origin, as a browser does."""

    def __init__(self, origin=None):
        self.cookie, self.origin = None, origin or chat.base

    def head(self, more=None):
        head = {"Accept": HTML, "Origin": self.origin, "Sec-Fetch-Site": "same-origin", **(more or {})}
        if self.cookie:
            head["Cookie"] = self.cookie
        return {k: v for k, v in head.items() if v is not None}

    def get(self, path, **more):
        return self._keep(call("GET", path, headers=self.head(more)))

    def post(self, path, form, **more):
        return self._keep(call("POST", path, form=form, headers=self.head(more)))

    def _keep(self, answer):
        if answer.headers["Set-Cookie"]:
            self.cookie = answer.headers["Set-Cookie"].split(";")[0]
        return answer


def bearer(token):
    return {"Authorization": "Bearer " + token}


class Events:
    """A server-sent event stream."""

    def __init__(self, path, token, last_event_id=None):
        self.conn = http.client.HTTPConnection("127.0.0.1", chat.port, timeout=5)
        head = {**bearer(token), "Accept": "text/event-stream"}
        if last_event_id is not None:
            head["Last-Event-ID"] = str(last_event_id)
        self.conn.request("GET", path, headers=head)
        self.res = self.conn.getresponse()
        self.status = self.res.status

    def next(self):
        event = {}
        while True:
            line = self.res.readline().decode()
            if not line:
                return None
            line = line.rstrip("\n")
            if not line and event:
                return event
            if line and not line.startswith(":"):
                key, value = line.split(": ", 1)
                event[key] = json.loads(value) if key == "data" else value

    def quiet(self, seconds):
        """True when nothing arrives for that long."""
        self.conn.sock.settimeout(seconds) if self.conn.sock else self.res.fp.raw._sock.settimeout(seconds)
        try:
            return self.next()
        except TimeoutError:
            return True

    def close(self):
        self.res.close()
        self.conn.close()


def sign_up(name):
    answer = Browser().post("/signup", {"name": name, "password": "password-" + name})
    assert answer.status == 303, (answer.status, answer.text)
    answer = call("POST", "/api/login", {"name": name, "password": "password-" + name})
    assert answer.status == 200, (answer.status, answer.text)
    return answer.json["access_token"]


def sign_in_and_accounts():
    ann = Browser()
    a = ann.get("/")
    check("a visitor goes to the sign-in page", (a.status, a.headers["Location"]), (303, "/login"))
    check(
        "an API caller gets JSON",
        (lambda r: (r.status, r.json))(call("GET", "/api/me")),
        (401, {"detail": "Not authenticated"}),
    )
    a = ann.get("/login")
    check(
        "sign-in page",
        (a.status, a.headers["Content-Type"], "<h1>Sign in</h1>" in a.text),
        (200, "text/html; charset=utf-8", True),
    )
    a = ann.post("/signup", {"name": "ann", "password": "password-ann"})
    check("sign up", (a.status, a.headers["Location"], a.text), (303, "/", ""))
    flags = a.headers["Set-Cookie"].split("; ")[1:]
    check("the cookie's flags", flags, ["Path=/", "Max-Age=43200", "Secure", "HttpOnly", "SameSite=Lax"])
    check("/me with the cookie", ann.get("/api/me").json, {"id": 1, "name": "ann"})
    a = Browser().post("/signup", {"name": "ann", "password": "password-ann"})
    check("a taken name", (a.status, "That name is taken" in a.text), (409, True))
    a = call("POST", "/signup", form={"name": "Bad Name", "password": "short"})
    check(
        "both mistakes at once",
        (a.status, [d["loc"] for d in a.json["detail"]]),
        (422, [["body", "name"], ["body", "password"]]),
    )
    a = Browser().post("/signup", {"name": "Bad Name", "password": "short"})
    check(
        "the same as a page",
        (a.status, a.headers["Content-Type"], a.text.count("<li>")),
        (422, "text/html; charset=utf-8", 2),
    )
    a = Browser().post("/login", {"name": "ann", "password": '"><script>x</script>'})
    check(
        "a wrong password", (a.status, a.headers["Set-Cookie"], "Wrong name or password" in a.text), (401, None, True)
    )
    a = Browser().post("/login", {"name": '"><script>x</script>', "password": "x"})
    check(
        "the form shows the name again, escaped",
        (a.status, "<script>" in a.text, "&lt;script&gt;" in a.text),
        (401, False, True),
    )
    a = Browser().post("/login", {"name": "ann", "password": "password-ann"})
    check("the right password", (a.status, a.headers["Location"]), (303, "/"))
    a = Browser().post("/login", {"name": "ann", "password": "password-ann"}, **{"Sec-Fetch-Site": "cross-site"})
    check("signing in from another site", (a.status, a.headers["Set-Cookie"]), (403, None))
    a = call("POST", "/api/login", {"name": "ann", "password": "nope"})
    check("API sign-in, wrong password", (a.status, a.json), (401, {"detail": "Wrong name or password"}))
    check("a made-up token", call("GET", "/api/me", token="a.b.c").status, 401)
    return ann


def csrf_and_sign_out(ann):
    form = {"name": "general", "topic": "Everything"}
    evil = Browser("https://evil.example")
    evil.cookie = ann.cookie
    check("CSRF: another origin", evil.post("/channels", form).status, 403)
    check("CSRF: no origin", ann.post("/channels", form, Origin=None).status, 403)
    a = ann.post("/channels", form)
    check("redirect after post", (a.status, a.headers["Location"]), (303, "/c/1"))
    check("the same name again", ann.post("/channels", form).status, 409)
    old = Browser()
    old.post("/login", {"name": "ann", "password": "password-ann"})
    kept = old.cookie
    a = old.post("/logout", {})
    check("sign out", (a.status, a.headers["Location"], old.cookie), (303, "/login", "__Host-chat="))
    old.cookie = kept
    check(
        "a stolen cookie is dead after signing out",
        (lambda r: (r.status, r.json))(old.get("/api/me", Accept="*/*")),
        (401, {"detail": "Signed out"}),
    )
    a = old.get("/c/1")
    check("and its browser goes to the sign-in page", (a.status, a.headers["Location"]), (303, "/login"))
    check("the other session still works", ann.get("/api/me").status, 200)


def pages(ann):
    a = ann.get("/")
    check("home", (a.status, a.headers["Location"]), (303, "/c/1"))
    a = ann.get("/nope<script>")
    check(
        "404 page",
        (a.status, a.headers["Content-Type"], "There is no such page" in a.text, "<script>" in a.text),
        (404, "text/html; charset=utf-8", True, False),
    )
    a = call("GET", "/nope")
    check("404 JSON", (a.status, a.json), (404, {"detail": "Not Found"}))
    a = ann.get("/boom")
    check("500 page", (a.status, "Something broke" in a.text, "secret detail" in a.text), (500, True, False))
    a = call("GET", "/boom")
    check("500 JSON", (a.status, a.json), (500, {"detail": "Internal Server Error"}))
    a = ann.get("/c/1")
    check("channel page", (a.status, "<h1>general</h1>" in a.text, a.headers["X-Frame-Options"]), (200, True, "DENY"))
    check("content security policy", (a.headers["Content-Security-Policy"] or "").split(";")[0], "default-src 'self'")
    check("a channel that is not there", ann.get("/c/99").status, 404)
    check("a channel number that is none", ann.get("/c/x").status, 404)
    a = call("GET", "/static/chat.js")
    check(
        "static file",
        (a.status, a.headers["Content-Type"].split(";")[0], a.headers["Cache-Control"]),
        (200, "text/javascript", "private, max-age=3600"),
    )
    check(
        "static file, unchanged",
        call("GET", "/static/chat.js", headers={"If-None-Match": a.headers["ETag"]}).status,
        304,
    )
    check("no way out of the static folder", call("GET", "/static/../app.sql").status, 404)
    check("no way out, encoded", call("GET", "/static/%2e%2e/app.sql").status, 404)


def messages(t):
    ann, bob, eve = t["ann"], t["bob"], t["eve"]
    check(
        "not a member yet",
        (lambda r: (r.status, r.json))(call("POST", "/api/channels/1/messages", {"text": "hi"}, bob)),
        (403, {"detail": "Join the channel first"}),
    )
    check("join", call("POST", "/api/channels/1/join", token=bob).status, 204)
    check("join twice", call("POST", "/api/channels/1/join", token=bob).status, 204)
    a = call("POST", "/api/channels/1/messages", {"text": "hello @ann and @nobody"}, bob)
    m = a.json
    check(
        "send",
        (a.status, {k: v for k, v in m.items() if k != "created_at"}),
        (
            201,
            {
                "id": 1,
                "author": "bob",
                "text": "hello @ann and @nobody",
                "edited": False,
                "deleted": False,
                "mentions": ["ann"],
                "reactions": [],
            },
        ),
    )
    check(
        "unread for ann", [(c["unread"], c["mentions"]) for c in call("GET", "/api/channels", token=ann).json], [(1, 1)]
    )
    check(
        "nothing unread for the sender",
        [(c["unread"], c["mentions"]) for c in call("GET", "/api/channels", token=bob).json],
        [(0, 0)],
    )
    check("mark read", call("PUT", "/api/channels/1/read", {"up_to": 1}, ann).status, 204)
    check(
        "then nothing is unread",
        [(c["unread"], c["mentions"]) for c in call("GET", "/api/channels", token=ann).json],
        [(0, 0)],
    )
    check(
        "empty message",
        (lambda r: (r.status, r.json["detail"][0]["type"]))(
            call("POST", "/api/channels/1/messages", {"text": ""}, bob)
        ),
        (422, "string_too_short"),
    )
    check("too long", call("POST", "/api/channels/1/messages", {"text": "x" * 4001}, bob).status, 422)
    check("no body", call("POST", "/api/channels/1/messages", {}, bob).json["detail"][0]["type"], "missing")

    a = call("PATCH", "/api/channels/1/messages/1", {"text": "hello @ann @eve"}, bob)
    check(
        "edit",
        (a.status, a.json["text"], a.json["edited"], a.json["mentions"]),
        (200, "hello @ann @eve", True, ["ann", "eve"]),
    )
    check("someone else's message", call("PATCH", "/api/channels/1/messages/1", {"text": "x"}, ann).status, 403)
    check("no such message", call("PATCH", "/api/channels/1/messages/77", {"text": "x"}, ann).status, 404)
    path = "/api/channels/1/messages/1/reactions/👍"
    check("react", [call("PUT", path, token=x).status for x in (ann, ann, bob)], [204] * 3)
    a = call("GET", "/api/channels/1/messages", token=eve)
    check("reactions", a.json[0]["reactions"], [{"emoji": "👍", "count": 2, "names": ["ann", "bob"]}])
    check(
        "take a reaction back",
        (
            call("DELETE", path, token=bob).status,
            call("GET", "/api/channels/1/messages", token=ann).json[0]["reactions"],
        ),
        (204, [{"emoji": "👍", "count": 1, "names": ["ann"]}]),
    )
    evil = '<script>alert(1)</script> <img src=x onerror=alert(2)> @ann & "q"'
    check("a message with a script", call("POST", "/api/channels/1/messages", {"text": evil}, bob).json["text"], evil)
    browser = Browser()
    browser.post("/login", {"name": "ann", "password": "password-ann"})
    page = browser.get("/c/1").text
    check(
        "is harmless on the page",
        (
            "<script>alert" in page,
            "<img src=x" in page,
            "&lt;script&gt;alert(1)" in page,
            '<span class="mention">@ann</span> &amp; &quot;q&quot;' in page,
        ),
        (False, False, True, True),
    )
    hits = browser.get("/search?" + urllib.parse.urlencode({"q": "<script>"})).text
    check("and in the search", ("<script>alert" in hits, hits.count("<li>")), (False, 1))
    mid = call("GET", "/api/channels/1/messages", token=bob).json[0]["id"]
    check("only the author deletes", call("DELETE", f"/api/channels/1/messages/{mid}", token=ann).status, 403)
    check("delete", call("DELETE", f"/api/channels/1/messages/{mid}", token=bob).status, 204)
    check("delete twice", call("DELETE", f"/api/channels/1/messages/{mid}", token=bob).status, 404)
    a = call("GET", "/api/channels/1/messages", token=bob).json[0]
    check("a deleted message has no text", (a["id"], a["text"], a["deleted"], a["mentions"]), (mid, "", True, []))
    a = browser.post("/c/1/messages", {"text": "from a form + more"})
    check("send with a form", (a.status, re.sub(r"\d+$", "N", a.headers["Location"])), (303, "/c/1#mN"))
    a = call("GET", "/api/channels/1/messages?limit=1", token=bob)
    check(
        "newest first, one page",
        ([m["text"] for m in a.json], 'rel="next"' in a.headers["Link"]),
        (["from a form + more"], True),
    )
    after = re.search(r"<(.*?)>", a.headers["Link"]).group(1)
    check("the next page", call("GET", "/api/channels/1/messages" + after, token=bob).json[0]["id"], mid)

    send = lambda body, key: call(
        "POST", "/api/channels/1/messages", {"text": body}, bob, headers={"Idempotency-Key": key}
    )
    one, two = send("once", "k1"), send("once", "k1")
    check(
        "sent twice, stored once",
        (one.status, two.status, one.json["id"] == two.json["id"], two.headers["Idempotent-Replayed"]),
        (201, 201, True, "true"),
    )
    check("the key for another message", send("other", "k1").status, 422)
    a = call("GET", "/api/search?q=ONCE", token=ann)
    check("search", [(h["channel"], h["author"], h["text"]) for h in a.json], [("general", "bob", "once")])
    check("a % is only a %", call("GET", "/api/search?q=%25", token=ann).json, [])
    check("search needs words", call("GET", "/api/search", token=ann).status, 422)


def private(t):
    ann, bob, eve = t["ann"], t["bob"], t["eve"]
    a = call("POST", "/api/channels", {"name": "board", "private": True}, ann)
    check(
        "private channel",
        (a.status, a.json, a.headers["Location"]),
        (201, {"id": a.json["id"], "name": "board", "topic": "", "private": True}, f"/api/channels/{a.json['id']}"),
    )
    ch = a.json["id"]
    call("POST", f"/api/channels/{ch}/messages", {"text": "the secret plan"}, ann)
    base = f"/api/channels/{ch}"
    check(
        "a channel that is not there",
        [call("GET", f"/api/channels/99{x}", token=ann).status for x in ("", "/messages", "/members", "/events")],
        [404] * 4,
    )
    tries = [
        ("GET", base, None),
        ("GET", base + "/messages", None),
        ("POST", base + "/messages", {"text": "x"}),
        ("POST", base + "/join", None),
        ("GET", base + "/members", None),
        ("PUT", base + "/members/eve", None),
        ("PUT", base + "/read", {"up_to": 1}),
        ("PATCH", base + "/messages/1", {"text": "x"}),
        ("DELETE", base + "/messages/1", None),
        ("PUT", base + "/messages/1/reactions/x", None),
        ("PUT", base + "/presence", {}),
        ("GET", base + "/events", None),
        ("GET", base + "/presence", None),
    ]
    for method, path, body in tries:
        a = call(method, path, body, eve)
        check(f"outsider: {method} {path}", (a.status, a.json), (404, {"detail": "No such channel"}))
    try:
        WebSocket(base + "/ws", bearer(eve))
        check("outsider: WebSocket", "open", "refused")
    except Refused as e:
        check("outsider: WebSocket", e.status, 404)
    check("outsider: not listed", [c["name"] for c in call("GET", "/api/channels", token=eve).json], ["general"])
    check("outsider: not found", call("GET", "/api/search?q=secret", token=eve).json, [])
    check(
        "nobody without a sign-in",
        (call("GET", base + "/events").status, call("GET", base + "/messages").status),
        (401, 401),
    )
    check("add a member", call("PUT", base + "/members/bob", token=ann).status, 204)
    check(
        "who is not there",
        (lambda r: (r.status, r.json))(call("PUT", base + "/members/zed", token=ann)),
        (404, {"detail": "No such person"}),
    )
    check("members", [m["name"] for m in call("GET", base + "/members", token=bob).json], ["ann", "bob"])
    check("bob reads it now", [m["text"] for m in call("GET", base + "/messages", token=bob).json], ["the secret plan"])
    check("bob cannot remove ann", call("DELETE", base + "/members/ann", token=bob).status, 403)

    live, sock = Events(base + "/events", bob), WebSocket(base + "/ws?last_id=1", bearer(bob))
    check("bob follows it", live.next()["data"]["text"], "the secret plan")
    check("remove bob", call("DELETE", base + "/members/bob", token=ann).status, 204)
    call("POST", base + "/messages", {"text": "bob is gone"}, ann)
    check("and his event stream ends without it", live.next(), None)
    check("and his WebSocket too", sock.recv(), None)
    check("with a reason", (sock.close_code, sock.close_reason), (4404, "No such channel"))


def live(t):
    ann, bob = t["ann"], t["bob"]
    a = call("POST", "/api/channels", {"name": "live"}, ann)
    base = f"/api/channels/{a.json['id']}"
    call("POST", base + "/join", token=bob)
    send = lambda text, who=ann: call("POST", base + "/messages", {"text": text}, who).json["id"]
    send("one")
    sse, sock = Events(base + "/events", bob), WebSocket(base + "/ws", bearer(bob))
    e, f = sse.next(), sock.recv()
    check("an event", (e["event"], e["id"], e["data"]["text"], e["data"]["author"]), ("created", "1", "one", "ann"))
    check("the same over WebSocket", f, e["data"])
    second = send("two")
    call("PATCH", f"{base}/messages/{second}", {"text": "two!"}, ann)
    check("send and edit", [sse.next()["data"]["text"] for _ in range(2)][-1], "two!")
    check("and over WebSocket", [sock.recv()["kind"] for _ in range(2)], ["created", "edited"])
    check("nothing is sent twice", sse.quiet(1), True)
    sse.close()
    sock.close()
    call("DELETE", f"{base}/messages/{second}", token=ann)
    send("while you were away")
    sse, sock = Events(base + "/events", bob, last_event_id=3), WebSocket(base + "/ws?last_id=3", bearer(bob))
    check(
        "resume with Last-Event-ID",
        [(e["id"], e["event"]) for e in (sse.next(), sse.next())],
        [("4", "deleted"), ("5", "created")],
    )
    check(
        "resume over WebSocket",
        [(m["id"], m["kind"], m["text"]) for m in (sock.recv(), sock.recv())],
        [(4, "deleted", ""), (5, "created", "while you were away")],
    )

    cookie = Browser()
    cookie.post("/login", {"name": "bob", "password": "password-bob"})
    WebSocket(base + "/ws", {"Cookie": cookie.cookie, "Origin": chat.base}).close()
    for name, origin in (("another site", {"Origin": "https://evil.example"}), ("no origin", {})):
        try:
            WebSocket(base + "/ws", {"Cookie": cookie.cookie, **origin})
            check(f"WebSocket from {name}", "open", "refused")
        except Refused as r:
            check(f"WebSocket from {name}", r.status, 403)
    try:
        WebSocket(base + "/ws")
        check("WebSocket without a sign-in", "open", "refused")
    except Refused as r:
        check("WebSocket without a sign-in", r.status, 401)

    who = Events(base + "/presence", ann)
    check("nobody here", who.next()["data"], {"here": [], "typing": []})
    call("PUT", base + "/presence", {"typing": True}, bob)
    check("bob types", who.next()["data"], {"here": ["bob"], "typing": ["bob"]})
    call("PUT", base + "/presence", {"typing": False}, bob)
    check("bob stops", who.next()["data"], {"here": ["bob"], "typing": []})
    check("quiet while nothing changes", who.quiet(1.2), True)
    who.close()
    counts = Events("/api/unread", bob)
    counts.next()
    send("ping @bob")
    mine = [c for c in counts.next()["data"]["channels"] if f"/api/channels/{c['id']}" == base][0]
    check("unread counts arrive", mine["mentions"], 1)
    counts.close()

    # Signing out ends open streams.
    token = call("POST", "/api/login", {"name": "bob", "password": "password-bob"}).json["access_token"]
    idle = [Events(base + "/presence", token), Events("/api/unread", token)]
    for stream in idle:
        stream.next()
    s2, w2 = Events(base + "/events?last_id=999", token), WebSocket(base + "/ws?last_id=999", bearer(token))
    check("API sign out", call("POST", "/api/logout", token=token).status, 204)
    check("ends an open event stream", s2.next(), None)
    check("ends the streams with nothing new", [stream.next() for stream in idle], [None, None])
    check("ends an open WebSocket", (w2.recv(), w2.close_code), (None, 4401))
    sse.close()
    sock.close()


def limits_and_crowds(t):
    a = call("POST", "/api/channels", {"name": "busy"}, t["ann"])
    base = f"/api/channels/{a.json['id']}"
    for who in t:
        call("POST", base + "/join", token=t[who])
    follower = Events(base + "/events", t["dan"])

    # Someone who waits more than 5 seconds for their turn gets a 409 and sends again, as the page does.
    def one(i):
        who = ["p1", "p2", "p3", "p4"][i % 4]
        for _ in range(5):
            status = call("POST", base + "/messages", {"text": f"n{i}"}, t[who]).status
            if status != 409:
                break
        return status

    with ThreadPoolExecutor(16) as pool:
        got = list(pool.map(one, range(60)))
    check("60 messages at once from four people", {s: got.count(s) for s in set(got)}, {201: 60})
    seen = [follower.next() for _ in range(60)]
    check("a follower gets each once, in order", [int(e["id"]) for e in seen], list(range(1, 61)))
    check("with every text", sorted(e["data"]["text"] for e in seen), sorted(f"n{i}" for i in range(60)))
    follower.close()
    with ThreadPoolExecutor(8) as pool:
        got = sorted(pool.map(lambda _: call("POST", "/api/channels", {"name": "race"}, t["ann"]).status, range(8)))
    check("eight people make the same channel", got, [201] + [409] * 7)
    got = [call("POST", base + "/messages", {"text": "spam"}, t["dan"]) for _ in range(21)]
    check(
        "20 in 10 seconds, then 429",
        ([g.status for g in got], got[-1].json, int(got[-1].headers["Retry-After"]) <= 10),
        ([201] * 20 + [429], {"detail": "Rate limit exceeded"}, True),
    )
    check("others are not held up", call("POST", base + "/messages", {"text": "fine"}, t["ann"]).status, 201)


def test_refuses_to_start_without_a_secret(folder):
    app = App("chat", folder, ENVIRONMENT, "CHAT_PORT")
    for secret in ("", "too short"):
        ran = app.run("app.sql", CHAT_SECRET=secret)
        check(f"starting with CHAT_SECRET={secret!r}", (ran.returncode != 0, "CHAT_SECRET" in ran.stderr), (True, True))


def test_readme(folder):
    app = App("chat", folder, ENVIRONMENT, "CHAT_PORT").start()
    try:
        page = (app.folder / "README.md").read_text()
        print(f"examples/chat/README.md: {check_curls(page, app.base)} commands answer as shown")
    finally:
        app.stop()


def main(folder):
    global chat
    chat = App("chat", folder / "main", ENVIRONMENT, "CHAT_PORT")
    # A route that fails, to see that a visitor doesn't learn why.
    script = chat.folder / "app.sql"
    boom = "CREATE ROUTE boom GET '/boom' AS SELECT error('secret detail') AS x;"
    script.write_text(script.read_text().replace("\nFROM quackapi_serve(", f"\n{boom}\nFROM quackapi_serve("))
    chat.start()
    try:
        ann = sign_in_and_accounts()
        csrf_and_sign_out(ann)
        pages(ann)
        t = {"ann": call("POST", "/api/login", {"name": "ann", "password": "password-ann"}).json["access_token"]}
        for name in ("bob", "eve", "dan", "p1", "p2", "p3", "p4"):
            t[name] = sign_up(name)
        messages(t)
        private(t)
        live(t)
        limits_and_crowds(t)
        before = call("GET", "/api/channels/1/messages", token=t["bob"]).json
        check("a clean stop", chat.stop(), 0)
        chat.start()
        check("messages survive a restart", call("GET", "/api/channels/1/messages", token=t["bob"]).json, before)
        check("so do sessions", call("GET", "/api/me", token=t["bob"]).json["name"], "bob")
        after = call("POST", "/api/channels/1/messages", {"text": "after"}, t["bob"]).json
        check("and numbering goes on", after["id"] > before[0]["id"], True)
    finally:
        chat.stop()
    test_refuses_to_start_without_a_secret(folder / "refuse")
    test_readme(folder / "readme")
    check.finish("examples/chat", chat.log)


def tera_is_missing():
    """Why tera can't be installed, or None when it is there."""
    readme = (test_examples.REPO / "examples/chat/README.md").read_text()
    install = next(block for block in readme.split("```sql\n")[1:] if "INSTALL tera" in block).split("```")[0]
    install = install.replace("INSTALL quackapi FROM community;", "")
    ran = subprocess.run([*test_examples.SHELL, "-c", install], capture_output=True, text=True, timeout=120)
    return ran.stderr.strip() if ran.returncode else None


if __name__ == "__main__":
    use_binaries(sys.argv)
    if reason := tera_is_missing():
        if os.environ.get("QUACKAPI_NETWORK_TESTS"):
            sys.exit(f"examples/chat needs the extension tera, which can't be installed: {reason}")
        print(
            f"SKIPPED, nothing was tested: examples/chat needs the extension tera, which can't be installed: {reason}"
        )
        sys.exit(0)
    with tempfile.TemporaryDirectory() as name:
        main(Path(name))
