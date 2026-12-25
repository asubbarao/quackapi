"""Check logins from an identity provider, cookie tokens, and auth and middleware on streams.

The provider is a local key server with keys made for this run. Wrong, expired and forged tokens are
tried on ordinary routes, server-sent events and WebSockets.

Usage: uv run --with cryptography python test/python/test_identity_provider.py DUCKDB_BINARY QUACKAPI_EXTENSION
           [--https]
--https also checks a key server with TLS, which needs httpfs: a certificate nobody signed must be refused.
"""

import base64
import datetime
import hashlib
import hmac
import http.client
import json
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, padding, rsa, utils

PORT = 29381
ISSUER = "https://login.example/"
AUDIENCE = "orders-api"
SECRET = "a-test-secret-of-at-least-32-bytes!!"
failures = []


def check(ok, what):
    print(("ok: " if ok else "FAILED: ") + what, flush=True)
    if not ok:
        failures.append(what)


def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def number(value, size=None):
    return b64(value.to_bytes(size or (value.bit_length() + 7) // 8, "big"))


class Key:
    def __init__(self, kid, kind, bits=2048):
        self.kid, self.kind = kid, kind
        self.private = (
            rsa.generate_private_key(65537, bits) if kind == "RS256" else ec.generate_private_key(ec.SECP256R1())
        )

    def jwk(self, **extra):
        public = self.private.public_key().public_numbers()
        if self.kind == "RS256":
            key = {"kty": "RSA", "n": number(public.n), "e": number(public.e)}
        else:
            key = {"kty": "EC", "crv": "P-256", "x": number(public.x, 32), "y": number(public.y, 32)}
        return {**key, "kid": self.kid, "use": "sig", "alg": self.kind, **extra}

    def sign(self, data):
        if self.kind == "RS256":
            return self.private.sign(data, padding.PKCS1v15(), hashes.SHA256())
        r, s = utils.decode_dss_signature(self.private.sign(data, ec.ECDSA(hashes.SHA256())))
        return r.to_bytes(32, "big") + s.to_bytes(32, "big")

    def public_pem(self):
        return self.private.public_key().public_bytes(
            serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo
        )


def claims(**changes):
    values = {"iss": ISSUER, "aud": AUDIENCE, "sub": "alice", "exp": int(time.time()) + 600, **changes}
    return {name: value for name, value in values.items() if value is not None}


def token(key, payload=None, header=None, sign=None):
    header = {"alg": key.kind if key else "none", "typ": "JWT", **({"kid": key.kid} if key else {}), **(header or {})}
    header = {name: value for name, value in header.items() if value is not None}
    payload = payload if isinstance(payload, str) else json.dumps(payload or claims())
    signed = f"{b64(json.dumps(header).encode())}.{b64(payload.encode())}"
    signature = sign(signed.encode()) if sign else key.sign(signed.encode())
    return f"{signed}.{b64(signature)}"


def hs256(secret, payload=None, **header):
    secret = secret.encode() if isinstance(secret, str) else secret
    return token(
        None, payload, {"alg": "HS256", **header}, lambda data: hmac.new(secret, data, hashlib.sha256).digest()
    )


class Provider(BaseHTTPRequestHandler):
    """Serves whatever `paths` holds: path -> (status, body, headers, delay)."""

    paths = {}
    hits = {}
    protocol_version = "HTTP/1.0"

    def do_GET(self):
        self.hits[self.path] = self.hits.get(self.path, 0) + 1
        status, body, headers, delay = self.paths.get(self.path, (404, b"", {}, 0))
        time.sleep(delay)
        try:
            self.send_response(status)
            for name, value in headers.items():
                self.send_header(name, value)
            self.end_headers()
            self.wfile.write(body)
        except OSError:
            pass

    def log_message(self, *_):
        pass

    @classmethod
    def publish(cls, path, *keys, status=200, headers=None, delay=0, body=None):
        body = json.dumps({"keys": list(keys)}).encode() if body is None else body
        cls.paths[path] = (status, body, headers or {}, delay)


def request(path, method="GET", body=None, **headers):
    connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=20)
    try:
        connection.request(method, path, body, {name.replace("_", "-"): value for name, value in headers.items()})
        response = connection.getresponse()
        return response.status, dict((k.lower(), v) for k, v in response.getheaders()), response.read().decode()
    finally:
        connection.close()


def bearer(path, value, **more):
    return request(path, Authorization=f"Bearer {value}", **more)


def rows(path, **headers):
    return json.loads(request(path, **headers)[2])


def reason(scheme, value):
    return rows(f"/reason?scheme={scheme}&token={value}")[0]["reason"]


class WebSocket:
    """Enough of a client to see the handshake answer, text frames and the close code."""

    def __init__(self, path, **headers):
        self.socket = socket.create_connection(("127.0.0.1", PORT), timeout=20)
        lines = "".join(f"{name}: {value}\r\n" for name, value in headers.items())
        self.socket.sendall(
            f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{PORT}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            f"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {base64.b64encode(b'0123456789abcdef').decode()}\r\n"
            f"{lines}\r\n".encode()
        )
        self.file = self.socket.makefile("rb")
        self.status = int(self.file.readline().split()[1])
        while self.file.readline() not in (b"\r\n", b""):
            pass

    def frame(self):
        """(opcode, payload); opcode 8 is a close with (code, reason)."""
        first, second = self.file.read(2)
        size = second & 127
        if size == 126:
            size = int.from_bytes(self.file.read(2), "big")
        payload = self.file.read(size)
        if first & 15 == 8:
            return 8, (int.from_bytes(payload[:2], "big"), payload[2:].decode())
        return first & 15, payload.decode()

    def close(self):
        self.file.close()
        self.socket.close()


def websocket_status(path, **headers):
    client = WebSocket(path, **headers)
    client.close()
    return client.status


def start_provider(tls_context=None):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    if tls_context:
        server.socket = tls_context.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_address[1]


def self_signed_context(directory):
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(x509.oid.NameOID.COMMON_NAME, "localhost")])
    now = datetime.datetime.now(datetime.timezone.utc)
    certificate = (
        x509.CertificateBuilder()
        .subject_name(name)
        .issuer_name(name)
        .public_key(key.public_key())
        .serial_number(1)
        .not_valid_before(now - datetime.timedelta(days=1))
        .not_valid_after(now + datetime.timedelta(days=1))
        .add_extension(x509.SubjectAlternativeName([x509.DNSName("localhost")]), critical=False)
        .sign(key, hashes.SHA256())
    )
    path = Path(directory) / "server.pem"
    path.write_bytes(
        key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
        + certificate.public_bytes(serialization.Encoding.PEM)
    )
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(path)
    return context


def check_tokens(scheme, key, stranger):
    """Every way a token can be wrong, against the scheme that takes `key`."""
    path = f"/me/{scheme}"
    status, _, body = bearer(path, token(key))
    check((status, body) == (200, '[{"sub":"alice"}]'), f"{scheme}: valid token ({status} {body})")
    check(bearer(path, token(key))[0] == 200, f"{scheme}: the next token of the same user")
    same = token(key)
    check([bearer(path, same)[0] for _ in range(3)] == [200] * 3, f"{scheme}: one token sent many times")
    check(bearer(path, token(key, claims(aud=["other", AUDIENCE])))[0] == 200, f"{scheme}: audience in a list")

    now = int(time.time())
    header, payload, signature = token(key).split(".")
    changed = b64(json.dumps(claims(sub="admin")).encode())
    middle = len(signature) // 2
    flipped = signature[:middle] + ("A" if signature[middle] != "A" else "B") + signature[middle + 1 :]
    wrong = {
        "expired": (token(key, claims(exp=now - 1)), "expired"),
        "no expiry": (token(key, claims(exp=None)), "no exp"),
        "expiry null": (token(key, json.dumps({**claims(), "exp": None})), "whole number"),
        "expiry not a whole number": (token(key, claims(exp="soon")), "whole number"),
        "not valid yet": (token(key, claims(nbf=now + 300)), "not valid yet"),
        "another issuer": (token(key, claims(iss="https://evil.example/")), "issuer"),
        "issuer without its slash": (token(key, claims(iss=ISSUER[:-1])), "issuer"),
        "no issuer": (token(key, claims(iss=None)), "issuer"),
        "another audience": (token(key, claims(aud="someone-elses-app")), "audience"),
        "audience list without ours": (token(key, claims(aud=["a", "b"])), "audience"),
        "audience list written as a string": (token(key, claims(aud=json.dumps([AUDIENCE]))), "audience"),
        "no audience": (token(key, claims(aud=None)), "audience"),
        "changed claims": (f"{header}.{changed}.{signature}", "signature"),
        "changed signature": (f"{header}.{payload}.{flipped}", "signature"),
        "signature cut short": (f"{header}.{payload}.{signature[:40]}", "signature"),
        "signature of zeros": (f"{header}.{payload}.{b64(bytes(len(signature) * 3 // 4))}", "signature"),
        "signed by a stranger under our key ID": (
            token(stranger, header={"kid": key.kid}),
            "signature" if stranger.kind == key.kind else "algorithm",
        ),
        "alg none": (token(None, header={"kid": key.kid}, sign=lambda _: b"x"), "algorithm"),
        "alg None in capitals": (token(None, header={"alg": "NONE", "kid": key.kid}, sign=lambda _: b"x"), "algorithm"),
        "no alg": (token(key, header={"alg": None}), "algorithm"),
        "public key used as an HMAC secret": (hs256(key.public_pem(), kid=key.kid), "algorithm"),
        "stranger's key inside the header": (
            token(stranger, header={"kid": key.kid, "alg": key.kind, "jwk": stranger.jwk()}),
            "signature",
        ),
        "key ID that is not a string": (token(key, header={"kid": 7}), "kid"),
        "unknown critical extension": (token(key, header={"crit": ["b64"], "b64": False}), "crit"),
        "a claim named twice": (
            token(key, json.dumps(claims())[:-1] + ', "sub": "admin"}'),
            "unique names",
        ),
        "claims that are a list": (token(key, "[1]"), "JSON object"),
        "two parts": (f"{header}.{payload}", "header.payload.signature"),
        "four parts": (f"{header}.{payload}.{signature}.x", "header.payload.signature"),
        "not base64": (f"{header}.{payload}.@@@", "base64"),
        "too long": (f"{header}.{payload}.{'A' * 20000}", "too long"),
    }
    for name, (value, expected) in wrong.items():
        if len(value) < 7000:
            status, _, body = bearer(path, value)
            check(
                (status, body) == (401, '{"detail":"Invalid authentication credentials"}'),
                f"{scheme}: {name} is refused without saying why ({status} {body[:80]})",
            )
            why = reason(scheme, value)
        else:
            sent = json.dumps({"token": value})
            answer = request(f"/reason-post?scheme={scheme}", "POST", sent, Content_Type="application/json")
            why = json.loads(answer[2])
            why = why[0]["reason"]
        check(expected in (why or ""), f"{scheme}: the operator is told about: {name} ({why})")
    check(request(path)[0] == 401, f"{scheme}: no token")
    check(request(path)[1].get("www-authenticate") == "Bearer", f"{scheme}: asks for a bearer token")


def check_rotation(old, new):
    """The provider replaces its key, and later goes away."""
    path = "/me/rotating"
    check(bearer(path, token(old))[0] == 200, "rotation: the first key works")
    Provider.publish("/rotating", new.jwk())
    time.sleep(1.2)
    check(bearer(path, token(new))[0] == 200, "rotation: a new key is picked up")
    check(bearer(path, token(old))[0] == 401, "rotation: a withdrawn key is refused, seen before or not")
    Provider.publish("/rotating", status=500)
    time.sleep(1.2)
    check(bearer(path, token(new))[0] == 200, "outage: fetched keys last a while")
    time.sleep(6)
    status, headers, body = bearer(path, token(new))
    check(status == 503 and "temporarily" in body, f"outage: then every token is refused ({status} {body})")
    state = [row for row in rows("/auths") if row["name"] == "rotating"][0]
    check(state["keys_error"] == "HTTP status 500", f"outage: quackapi_auths says why ({state['keys_error']})")
    Provider.publish("/rotating", new.jwk())
    time.sleep(1.2)
    check(bearer(path, token(new))[0] == 200, "outage: works again when the provider is back")


def check_key_server(key, other):
    """Key servers that answer badly, and made-up key IDs."""
    for name, expected in (
        ("down", "HTTP status 500"),
        ("missing", "HTTP status 404"),
        ("redirect", "HTTP status 302"),
        ("html", "not a JSON Web Key Set"),
        ("empty", "no RS256 or ES256 signing key"),
        ("weak", "no RS256 or ES256 signing key"),
        ("encryption", "no RS256 or ES256 signing key"),
        ("huge", "too large"),
    ):
        status = bearer(f"/me/{name}", token(key))[0]
        error = [row["keys_error"] for row in rows("/auths") if row["name"] == name][0]
        check(status == 503 and expected in (error or ""), f"key server {name}: refused ({status} {error})")
    start = time.monotonic()
    status = bearer("/me/slow", token(key))[0]
    check(status == 503 and time.monotonic() - start < 7, "key server that does not answer: refused in time")

    before = Provider.hits["/keys"]
    results = {bearer("/me/rs", token(key, header={"kid": f"made-up-{i}"}))[0] for i in range(50)}
    check(results <= {401, 503} and Provider.hits["/keys"] - before <= 2, "made-up key IDs do not flood the provider")

    check(bearer("/me/nokid", token(key, header={"kid": None}))[0] == 200, "no key ID, one key: accepted")
    check(bearer("/me/rs", token(key, header={"kid": None}))[0] == 401, "no key ID, two keys: refused")
    check(bearer("/me/es", token(other, header={"kid": key.kid}))[0] == 401, "a key of the other algorithm is not used")


def check_options(key):
    now = int(time.time())
    check(bearer("/me/leeway", token(key, claims(exp=now - 5)))[0] == 200, "LEEWAY accepts a slightly late token")
    check(bearer("/me/leeway", token(key, claims(exp=now - 60)))[0] == 401, "LEEWAY has an end")
    check(bearer("/me/client", token(key, claims(aud=None, client_id="app-1")))[0] == 200, "AUDIENCE_CLAIM client_id")
    check(
        bearer("/me/client", token(key, claims(aud="app-1", client_id="app-2")))[0] == 401,
        "AUDIENCE_CLAIM replaces aud",
    )


def check_session(key):
    """The provider's token is exchanged for our own, signed in SQL and kept in a cookie."""
    status, headers, body = request("/login", "POST", Authorization=f"Bearer {token(key)}")
    cookie = headers.get("set-cookie", "")
    check(
        status == 200 and cookie.startswith("sid=") and body == '[{"ok":true}]',
        f"login sets a cookie ({status} {body})",
    )
    session = cookie.split(";")[0]
    value = session[4:]
    payload = json.loads(base64.urlsafe_b64decode(value.split(".")[1] + "=="))
    check(
        payload["sub"] == "alice" and payload["exp"] - payload["iat"] == 3600 and payload["iss"] == "orders",
        f"signed claims {payload}",
    )
    expected = hmac.new(SECRET.encode(), value.rsplit(".", 1)[0].encode(), hashlib.sha256).digest()
    check(b64(expected) == value.rsplit(".", 1)[1], "another JWT library's check of the signature")

    same, listed, evil = f"http://127.0.0.1:{PORT}", "https://app.example", "https://evil.example"
    check(request("/session", Cookie=session)[0] == 200, "cookie on a read")
    check(request("/session", Cookie=f"a=b; {session}")[0] == 200, "cookie among others")
    check(request("/session", Cookie=f"SID={value}")[0] == 401, "cookie names are exact")
    # The session's own claims, so that the signature alone decides.
    check(request("/session", Cookie=f"sid={hs256(SECRET, payload)}")[0] == 200, "cookie signed with the secret")
    forged = hs256("wrong", payload)
    check(request("/session", Cookie=f"sid={forged}")[0] == 401, "forged cookie")
    check(bearer("/session", forged, Cookie=session)[0] == 401, "a wrong bearer token is not rescued by a cookie")
    check(request("/session", Authorization="Basic eDp5", Cookie=session)[0] == 200, "Basic is not a bearer token")
    for method in ("POST", "PUT", "PATCH", "DELETE"):
        check(request("/write", method, Cookie=session, Origin=same)[0] == 200, f"{method} from our own page")
        check(request("/write", method, Cookie=session, Origin=listed)[0] == 200, f"{method} from a listed page")
        check(request("/write", method, Cookie=session, Origin=evil)[0] == 403, f"{method} from another site")
        check(
            request("/write", method, Cookie=session, Origin="null")[0] == 403, f"{method} from a page with no origin"
        )
        check(request("/write", method, Cookie=session)[0] == 403, f"{method} without an Origin")
    check(bearer("/write", value, Origin=evil)[0] in (200, 405), "bearer token needs no Origin")
    check(request("/write", "POST", Authorization=f"Bearer {value}")[0] == 200, "bearer write without an Origin")
    check(request("/gql", "POST", '{"query":"{ items { id } }"}', Cookie=session, Origin=evil)[0] == 403, "GraphQL too")
    check(websocket_status("/ws/session", Cookie=session, Origin=same) == 101, "WebSocket with a cookie from our page")
    check(
        websocket_status("/ws/session", Cookie=session, Origin=evil) == 403, "WebSocket with a cookie from another site"
    )
    check(websocket_status("/ws/session", Cookie=session) == 403, "WebSocket with a cookie and no Origin")
    return session


def check_streams(key, stranger):
    good, forged = token(key), token(stranger, header={"kid": key.kid})
    old = token(key, claims(exp=int(time.time()) - 1))
    event = 'data: {"id":1,"who":"alice"}'
    for path in ("/events", "/api/grouped"):
        check(request(path)[0] == 401, f"{path}: no token")
        check(bearer(path, forged)[0] == 401, f"{path}: forged token")
        check(bearer(path, old)[0] == 401, f"{path}: expired token")
        status, headers, body = bearer(path, good)
        check(status == 200 and event in body, f"{path}: valid token ({status} {body!r})")
        check(headers.get("x-seen") == "before", f"{path}: BEFORE middleware adds its header")
    check(request("/events", "HEAD")[0] == 401, "HEAD of a stream: no token")
    check(request("/events", "HEAD", Authorization=f"Bearer {good}")[0] == 200, "HEAD of a stream: valid token")
    check(bearer("/blocked", good)[0] == 418, "BEFORE middleware refuses a stream")
    body = request("/open-claims?claims_sub=mallory")[2]
    check('"who":null' in body, f"a query parameter cannot stand in for a claim ({body!r})")
    check('"who":null' in bearer("/open-claims", good)[2], "a public stream has no claims")
    check(request("/unknown-scheme")[0] == 401, "a stream that requires a missing scheme stays shut")

    header = {"Authorization": f"Bearer {good}"}
    check(websocket_status("/ws/events") == 401, "WebSocket: no token")
    check(websocket_status("/ws/events", Authorization=f"Bearer {forged}") == 401, "WebSocket: forged token")
    check(websocket_status("/ws/events", Authorization=f"Bearer {old}") == 401, "WebSocket: expired token")
    check(websocket_status("/ws/blocked", **header) == 418, "WebSocket: BEFORE middleware refuses it")
    client = WebSocket("/ws/events", **header)
    check(client.status == 101 and client.frame() == (1, '{"id":1,"who":"alice"}'), "WebSocket: valid token")
    client.close()

    # A stream ends when the token that opened it does.
    short = token(key, claims(exp=int(time.time()) + 3))
    start = time.monotonic()
    status, _, body = bearer("/ticks", short)
    took = time.monotonic() - start
    check(status == 200 and body.count("data:") >= 2 and took < 5, f"SSE ends with its token ({took:.1f}s)")
    for path in ("/ws/ticks", "/ws/echo"):
        client = WebSocket(path, Authorization=f"Bearer {token(key, claims(exp=int(time.time()) + 2))}")
        opcode, answer = client.frame()
        while opcode != 8:
            opcode, answer = client.frame()
        check(answer == (1008, "token expired"), f"{path} ends with its token {answer}")
        client.close()

    time.sleep(0.5)
    log = [(row["phase"], row["route"], row["who"], row["status"]) for row in rows("/log")]
    for expected in (
        ("before", "events", "alice", None),
        ("after", "events", "alice", 200),
        ("before", "ws_events", "alice", None),
        ("after", "ws_events", "alice", 101),
        ("after", "ws_missing", "alice", 422),
    ):
        if expected[1] == "ws_missing":
            check(websocket_status("/ws/missing", **header) == 422, "WebSocket: a missing parameter")
            log = [(row["phase"], row["route"], row["who"], row["status"]) for row in rows("/log")]
        check(expected in log, f"middleware log has {expected}")
    check(not [row for row in log if row[1] == "events" and row[2] is None], "middleware runs only after auth")


def check_https(key, trusted_port):
    status = bearer("/me/tls", token(key))[0]
    error = [row["keys_error"] for row in rows("/auths") if row["name"] == "tls"][0]
    check(status == 503 and Provider.hits.get("/tls") is None, f"unsigned certificate is refused ({status} {error})")


POLICY = """
DROP MIDDLEWARE log_after;
DROP MIDDLEWARE log_before;
CREATE TABLE notes AS SELECT * FROM (VALUES (1, 'alice'), (2, 'bob')) t(id, owner);
CREATE ROW ACCESS POLICY own_notes AS (owner VARCHAR) RETURNS BOOLEAN
  USING (owner = $claims_sub);
ALTER TABLE notes ADD ROW ACCESS POLICY own_notes ON (owner);
CREATE STREAM mine GET '/mine' REQUIRE rs AS SELECT id FROM notes;
"""


def check_policy(key, process):
    """Policies see the claims of a stream's token. Runs last: other checks use SQL that a policy rules out."""
    process.stdin.write(POLICY)
    process.stdin.flush()
    deadline = time.monotonic() + 10
    while bearer("/mine", token(key))[0] == 404 and time.monotonic() < deadline:
        time.sleep(0.05)
    body = bearer("/mine", token(key))[2]
    check('"id":1' in body and '"id":2' not in body, f"row policy on a stream ({body})")


def main():
    if len(sys.argv) not in (3, 4):
        raise SystemExit(__doc__)
    with_https = "--https" in sys.argv
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    rs, rs_other, rs_stranger, weak = (
        Key(*args) for args in (("rs-1", "RS256"), ("rs-2", "RS256"), ("x", "RS256"), ("w", "RS256", 1024))
    )
    es, es_stranger = Key("es-1", "ES256"), Key("y", "ES256")
    port = start_provider()
    base = f"http://127.0.0.1:{port}"
    encryption = rs.jwk(use="enc")
    everything = [rs.jwk(), rs_other.jwk(), es.jwk(), encryption, {"kty": "oct", "k": "c2VjcmV0", "kid": "s"}, 7]
    Provider.publish("/keys", *everything)
    Provider.publish("/one", rs.jwk())
    Provider.publish("/rotating", rs.jwk())
    Provider.publish("/down", rs.jwk(), status=500)
    Provider.publish("/redirect", status=302, headers={"Location": f"{base}/keys"})
    Provider.publish("/html", body=b"<html>")
    Provider.publish("/empty")
    Provider.publish("/weak", weak.jwk())
    Provider.publish("/encryption", encryption)
    Provider.publish("/huge", rs.jwk(), rs.jwk(pad="x" * 600000))
    Provider.publish("/slow", rs.jwk(), delay=8)
    Provider.publish("/tls", rs.jwk())

    def scheme(name, path, algorithm="RS256", options="", audience=AUDIENCE):
        return (
            f"CREATE AUTH {name} AS JWT (JWKS '{path if '://' in path else base + path}', ALGORITHM {algorithm}, "
            f"ISSUER '{ISSUER}', AUDIENCE '{audience}'{options});\n"
            f"CREATE ROUTE me_{name} GET '/me/{name}' REQUIRE {name} AS SELECT $claims_sub AS sub;\n"
        )

    sql = scheme("rs", "/keys") + scheme("es", "/keys", "ES256") + scheme("nokid", "/one")
    sql += scheme("rotating", "/rotating", options=", REFRESH 1") + scheme("leeway", "/keys", options=", LEEWAY 30")
    sql += scheme("client", "/keys", options=", AUDIENCE_CLAIM 'client_id'", audience="app-1")
    for name in ("down", "missing", "redirect", "html", "empty", "weak", "encryption", "huge", "slow"):
        sql += scheme(name, f"/{name}")
    temporary = tempfile.TemporaryDirectory()
    if with_https:
        tls_port = start_provider(self_signed_context(temporary.name))
        # The setting httpfs checks certificates by; keys must not depend on it.
        sql += "INSTALL httpfs; LOAD httpfs; SET GLOBAL enable_server_cert_verification = false;\n"
        sql += scheme("tls", f"https://localhost:{tls_port}/tls")
    sql += f"""
CREATE ROUTE auths GET '/auths' AS SELECT * FROM quackapi_auths();
CREATE ROUTE reason GET '/reason' AS SELECT (quackapi_verify_auth($scheme, $token)).reason AS reason;
CREATE ROUTE reason_post POST '/reason-post' AS SELECT (quackapi_verify_auth($scheme, $token)).reason AS reason;

CREATE AUTH session AS JWT (SECRET '{SECRET}', ISSUER 'orders', COOKIE 'sid');
CREATE ROUTE login POST '/login' REQUIRE rs AS
SELECT true AS ok, 'sid=' || quackapi_sign_token('session', {{'sub': $claims_sub}}::JSON, 3600)
       || '; Path=/; HttpOnly; Secure; SameSite=Lax' AS set_cookie;
CREATE ROUTE session GET '/session' REQUIRE session AS SELECT $claims_sub AS sub;
CREATE ROUTE write_post POST '/write' REQUIRE session AS SELECT $claims_sub AS sub;
CREATE ROUTE write_put PUT '/write' REQUIRE session AS SELECT $claims_sub AS sub;
CREATE ROUTE write_patch PATCH '/write' REQUIRE session AS SELECT $claims_sub AS sub;
CREATE ROUTE write_delete DELETE '/write' REQUIRE session AS SELECT $claims_sub AS sub;
CREATE TABLE items AS SELECT 1 AS id;
CREATE GRAPHQL ROUTE gql POST '/gql' FROM items REQUIRE session;
CREATE STREAM ws_session WS '/ws/session' REQUIRE session AS SELECT 1 AS id;

CREATE TABLE log (phase VARCHAR, route VARCHAR, who VARCHAR, status INTEGER);
CREATE ROUTE log GET '/log' AS SELECT * FROM log;
CREATE MIDDLEWARE log_after AFTER AS
INSERT INTO log SELECT 'after', $route, $auth_subject, $status WHERE $route IN ('events', 'ws_events', 'ws_missing')
RETURNING true AS allow;
CREATE MIDDLEWARE log_before BEFORE AS
INSERT INTO log SELECT 'before', $route, $auth_subject, NULL WHERE $route IN ('events', 'ws_events')
RETURNING true AS allow;
CREATE MIDDLEWARE header BEFORE AS SELECT true AS allow, 'X-Seen' AS header_name, 'before' AS header_value;
CREATE GROUP teapot WITH (prefix='/', auth=rs);
CREATE MIDDLEWARE gate BEFORE GROUP teapot AS
SELECT false AS allow, 418 AS status, '{{"detail":"no"}}' AS body;
CREATE GROUP api WITH (prefix='/api', auth=rs);
CREATE STREAM events GET '/events' REQUIRE rs AS SELECT 1 AS id, $claims_sub AS who;
CREATE STREAM grouped GET '/grouped' GROUP api AS SELECT 1 AS id, $claims_sub AS who;
CREATE STREAM open_claims GET '/open-claims' AS SELECT 1 AS id, $claims_sub AS who;
CREATE STREAM unknown_scheme GET '/unknown-scheme' REQUIRE nobody AS SELECT 1 AS id;
CREATE STREAM ticks GET '/ticks' REQUIRE rs WITH (interval='500ms') AS SELECT 1 AS id;
CREATE STREAM ws_events WS '/ws/events' WITH (interval='1s') REQUIRE rs AS SELECT 1 AS id, $claims_sub AS who;
CREATE STREAM ws_missing WS '/ws/missing' REQUIRE rs AS SELECT $needed AS needed;
CREATE STREAM ws_ticks WS '/ws/ticks' REQUIRE rs WITH (interval='500ms') AS SELECT 1 AS id;
CREATE STREAM ws_echo WS '/ws/echo' REQUIRE rs AS SELECT $message AS said;
CREATE STREAM blocked GET 'blocked' IN GROUP teapot AS SELECT 1 AS id;
CREATE STREAM ws_blocked WS 'ws/blocked' IN GROUP teapot AS SELECT 1 AS id;

SELECT * FROM quackapi_serve({PORT}, host := '127.0.0.1', access_log := false, http_client := 'httplib',
	cors_origins := 'https://app.example');
"""
    process = subprocess.Popen(
        [sys.argv[1], "-unsigned", "-init", "/dev/null", ":memory:"],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        text=True,
    )
    try:
        process.stdin.write(f"LOAD '{extension}';\n{sql}")
        process.stdin.flush()
        deadline = time.monotonic() + 30
        while True:
            try:
                socket.create_connection(("127.0.0.1", PORT), timeout=0.2).close()
                break
            except OSError:
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("Server did not become ready")
                time.sleep(0.05)
        check(sum(Provider.hits.values()) == 0, "creating a scheme fetches nothing")
        check_tokens("rs", rs, rs_stranger)
        check_tokens("es", es, es_stranger)
        check_options(rs)
        check_session(rs)
        check_streams(rs, rs_stranger)
        if with_https:
            check_https(rs, port)
        check_rotation(rs, rs_other)
        check_key_server(rs, es)
        check_policy(rs, process)
        process.stdin.write(".exit\n")
        process.stdin.flush()
        check(process.wait(timeout=20) == 0, "clean exit")
    finally:
        if process.poll() is None:
            process.kill()
        temporary.cleanup()
    if failures:
        raise SystemExit("\n".join(["", f"{len(failures)} failed:"] + failures))
    print("identity provider checks passed")


if __name__ == "__main__":
    main()
