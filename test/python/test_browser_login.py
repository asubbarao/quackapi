"""Check CREATE LOGIN: a browser signs in with an identity provider and gets a session.

The provider is a stand-in on this machine. It insists on PKCE, the registered redirect address and
codes that work once, and it can be told to answer with a wrong or forged ID token. A second one has only
OAuth 2.0 and tells who signed in at an API address, the way GitHub does.

Usage: uv run --with cryptography python test/python/test_browser_login.py DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import base64
import hashlib
import http.client
import json
import secrets
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, parse_qsl, quote, unquote, urlencode, urlsplit

import test_identity_provider as idp
from test_identity_provider import SECRET, Key, b64, check, failures, hs256, token

PORT = 29382
APP = f"http://127.0.0.1:{PORT}"
CLIENT_SECRET = "s3cret/+ &:%'x"
rs, es, stranger = Key("rs-1", "RS256"), Key("es-1", "ES256"), Key("rs-1", "RS256")


class StandIn(BaseHTTPRequestHandler):
    """One provider per first path segment: /basic, /post, /public, ... each with its own settings."""

    protocol_version = "HTTP/1.0"
    base = ""
    codes = {}
    token_requests = []
    documents = {}  # provider -> changes to its discovery document
    id_token = None  # called with the honest claims, returns the ID token to send
    down = set()
    silent = set()

    def answer(self, status, body, **headers):
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(json.dumps(body).encode())

    def do_GET(self):
        url = urlsplit(self.path)
        _, provider, path = url.path.split("/", 2)
        issuer = f"{self.base}/{provider}"
        if provider in self.down:
            return self.answer(500, {})
        if path == ".well-known/openid-configuration":
            document = {
                "issuer": issuer,
                "authorization_endpoint": f"{issuer}/authorize?tenant=1",
                "token_endpoint": f"{issuer}/token",
                "jwks_uri": f"{issuer}/keys",
                **self.documents.get(provider, {}),
            }
            return self.answer(200, document)
        if path == "keys":
            return self.answer(200, {"keys": [rs.jwk(), es.jwk()]})
        # The person signs in and agrees at once.
        query = dict(parse_qsl(url.query))
        code = secrets.token_urlsafe(8) + "/+="
        self.codes[code] = {**query, "issuer": issuer}
        parameters = {"code": code, "state": query["state"]}
        if provider == "iss":
            parameters["iss"] = issuer
        return self.answer(302, {}, Location=f"{query['redirect_uri']}?{urlencode(parameters)}")

    def do_POST(self):
        provider = self.path.split("/")[1]
        form = {
            name: values[0]
            for name, values in parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode()).items()
        }
        self.token_requests.append(form)
        if provider in self.silent:
            time.sleep(8)
        if self.headers.get("Authorization"):
            user, _, password = base64.b64decode(self.headers["Authorization"].split()[1]).decode().partition(":")
            client = ("basic", unquote(user), unquote(password))
        else:
            client = ("body", form.get("client_id"), form.get("client_secret"))
        expected = {
            "post": ("body", "orders", CLIENT_SECRET),
            "public": ("body", "orders", None),
        }.get(provider, ("basic", "orders", CLIENT_SECRET))
        if client != expected:
            return self.answer(401, {"error": "invalid_client"})
        grant = self.codes.pop(form.get("code"), None)  # a code works once
        challenge = b64(hashlib.sha256(form.get("code_verifier", "").encode()).digest())
        if (
            not grant
            or form["grant_type"] != "authorization_code"
            or grant["code_challenge_method"] != "S256"
            or grant["code_challenge"] != challenge
            or grant["redirect_uri"] != form["redirect_uri"]
        ):
            return self.answer(400, {"error": "invalid_grant"})
        honest = {
            "iss": grant["issuer"],
            "aud": "orders",
            "sub": "alice",
            "exp": int(time.time()) + 300,
            "nonce": grant["nonce"],
            "email": 'al"ice@example.com',
            "email_verified": True,
            "groups": ["a", "b"],
        }
        sign = StandIn.id_token or (lambda claims: token(es if provider == "es" else rs, claims))
        value = sign(honest)
        return self.answer(200, {"token_type": "Bearer", **({"id_token": value} if value else {})})

    def log_message(self, *_):
        pass


class Browser:
    """Keeps cookies and follows redirects by hand."""

    def __init__(self):
        self.cookies, self.set_cookies = {}, []

    def get(self, url, **headers):
        parts = urlsplit(url)
        connection = http.client.HTTPConnection(parts.netloc or f"127.0.0.1:{PORT}", timeout=20)
        ours = not parts.netloc or parts.port == PORT
        if ours and self.cookies:
            headers["Cookie"] = "; ".join(f"{name}={value}" for name, value in self.cookies.items())
        connection.request("GET", parts.path + (f"?{parts.query}" if parts.query else ""), headers=headers)
        response = connection.getresponse()
        body = response.read().decode()
        self.set_cookies = [value for name, value in response.getheaders() if name.lower() == "set-cookie"]
        for cookie in self.set_cookies if ours else []:
            name, _, value = cookie.split(";")[0].partition("=")
            self.cookies.pop(name, None)
            if "Max-Age=0" not in cookie:
                self.cookies[name] = value
        connection.close()
        return response.status, response.headers.get("Location"), body

    def to_callback(self, path):
        """Start a login and pass the provider's pages. The callback address, not yet visited."""
        status, location, body = self.get(path)
        if status != 302:
            return f"{status} {body}"
        return self.get(location)[1]

    def sign_in(self, path):
        return self.get(self.to_callback(path))


class PlainOAuth(StandIn):
    """GitHub's manners: secret in the body, errors with status 200, no ID token, a User-Agent or nothing."""

    codes = {}
    user = emails = token_answer = None  # what to answer instead
    calls = []

    HONEST = {"id": 583231, "login": "octocat", "name": "Mona", "email": "public@example.com", "bio": None}
    EMAILS = [
        {"email": "old@example.com", "primary": False, "verified": True},
        {"email": "mona@example.com", "primary": True, "verified": True, "visibility": None},
    ]
    ACCESS = "gho_SECRET-access-token"

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path == "/authorize":
            query = dict(parse_qsl(url.query))
            code = secrets.token_urlsafe(8)
            self.codes[code] = query
            # GitHub has sent iss without telling anyone.
            back = urlencode({"code": code, "state": query["state"], "iss": "https://github.com/login/oauth"})
            return self.answer(302, {}, Location=f"{query['redirect_uri']}?{back}")
        self.calls.append((url.path, dict(self.headers)))
        if self.headers.get("Authorization") != f"Bearer {self.ACCESS}" or not self.headers.get("User-Agent"):
            return self.answer(403, {})
        honest, instead = {
            "/user": (self.HONEST, PlainOAuth.user),
            "/user/emails": (self.EMAILS, PlainOAuth.emails),
            "/deep": ({"data": {"id": "u-7", "username": "deep"}}, None),
        }[url.path]
        return self.answer(*(instead or (200, honest)))

    def do_POST(self):
        form = dict(parse_qsl(self.rfile.read(int(self.headers["Content-Length"])).decode()))
        if self.headers.get("Authorization"):
            user, _, password = base64.b64decode(self.headers["Authorization"].split()[1]).decode().partition(":")
            form.update(client_id=unquote(user), client_secret=unquote(password), place="header")
        grant = self.codes.pop(form.get("code"), None)
        challenge = b64(hashlib.sha256(form.get("code_verifier", "").encode()).digest())
        if (form.get("client_id"), form.get("client_secret")) != ("orders", CLIENT_SECRET):
            return self.answer(200, {"error": "incorrect_client_credentials"})
        if (form.get("place") == "header") != grant["redirect_uri"].endswith("/general"):
            return self.answer(200, {"error": "secret_in_the_wrong_place"})
        if not grant or grant["code_challenge"] != challenge or grant["redirect_uri"] != form["redirect_uri"]:
            return self.answer(200, {"error": "bad_verification_code"})
        return self.answer(200, PlainOAuth.token_answer or {"access_token": self.ACCESS, "token_type": "bearer"})


def check_plain_oauth():
    browser = Browser()
    status, location, body = browser.sign_in("/login/hub?return_to=/orders")
    check((status, location) == (302, "/orders"), f"GitHub: signed in ({status} {body} {last_error('hub')})")
    user = json.loads(browser.get("/who")[2])
    expected = {"sub": "583231", "login": "hub", "email": "mona@example.com", "verified": "true"}
    expected.update(username="octocat", role=None)
    check(user == [expected], f"GitHub: the number is the subject, the address is the verified one ({user})")
    session = base64.urlsafe_b64decode(browser.cookies["sid"].split(".")[1] + "==").decode()
    check("gho_" not in session and "gho_" not in str(browser.cookies), "the access token is not in a cookie")
    query = dict(parse_qsl(urlsplit(Browser().get("/login/hub")[1]).query))
    check(query["scope"] == "read:user user:email" and "nonce" not in query, "GitHub: scopes, and no nonce")

    browser = Browser()
    check(browser.sign_in("/login/general")[0] == 302, f"general form ({last_error('general')})")
    user = json.loads(browser.get("/who")[2])[0]
    check((user["sub"], user["username"]) == ("u-7", "deep"), f"a subject inside an object ({user})")
    check("scope" not in dict(parse_qsl(urlsplit(Browser().get("/login/general")[1]).query)), "no scope unless asked")

    # Who may enter
    browser = Browser()
    check(browser.sign_in("/login/members")[0] == 302, f"a member may enter ({last_error('members')})")
    check(json.loads(browser.get("/who")[2])[0]["role"] == "admin", "a column of ALLOW is a claim")
    browser = Browser()
    check(browser.sign_in("/login/recased")[0] == 302, f"ALLOW in other case ({last_error('recased')})")
    user = json.loads(browser.get("/who")[2])[0]
    check((user["username"], user["email"]) == ("ours", None), f"ALLOW wins over the provider in any case ({user})")
    PlainOAuth.user = (200, {**PlainOAuth.HONEST, "id": 99})  # the member's old name, now someone else's
    browser = Browser()
    status, location, body = browser.sign_in("/login/members")
    check(status == 403 and "may not sign in" in body and not browser.set_cookies, f"a stranger may not ({body})")
    check("no row for the user 99" in last_error("members"), "the operator is told who")
    check(idp.request("/health")[0] == 200, "the server is fine")
    PlainOAuth.user = None
    browser = Browser()
    check(browser.sign_in("/login/allowed")[0] == 302, "ALLOW works with OpenID Connect")
    browser = Browser()
    check(browser.sign_in("/login/not_allowed")[0] == 403, "and refuses with it")

    for what, change, reason in (
        ("no subject", {"user": (200, {"login": "octocat"})}, 'no "id"'),
        ("a null subject", {"user": (200, {"id": None})}, 'no "id"'),
        ("a list as subject", {"user": (200, {"id": [1]})}, 'no "id"'),
        ("a list for a user", {"user": (200, [1])}, "not a JSON object"),
        ("an unknown token", {"user": (401, {"message": "Bad credentials"})}, "HTTP status 401"),
        ("no access to addresses", {"emails": (404, {})}, "HTTP status 404"),
        ("addresses that are no list", {"emails": (200, {})}, "not a JSON list"),
        ("a refusal with status 200", {"token_answer": {"error": "bad_verification_code"}}, "bad_verification_code"),
        ("no access token", {"token_answer": {"scope": ""}}, "no access_token"),
        ("another kind of token", {"token_answer": {"access_token": "x", "token_type": "mac"}}, "not a bearer"),
        ("a token with a line break", {"token_answer": {"access_token": "x\r\nHost: y"}}, "into a header"),
    ):
        for name, value in change.items():
            setattr(PlainOAuth, name, value)
        browser = Browser()
        refused(f"GitHub: {what}", browser.sign_in("/login/hub"), "hub", reason, browser)
        PlainOAuth.user = PlainOAuth.emails = PlainOAuth.token_answer = None
    PlainOAuth.emails = (200, [{"email": "mona@example.com", "primary": True, "verified": False}])
    browser = Browser()
    browser.sign_in("/login/hub")
    user = json.loads(browser.get("/who")[2])[0]
    check(user["email"] is None and user["verified"] is None, f"an unverified address is left out ({user})")
    PlainOAuth.emails = None

    browser = Browser()
    callback = browser.to_callback("/login/hub")
    refused("GitHub: another browser", Browser().get(callback), "hub", "no login was started", Browser())
    check(browser.get(callback)[0] == 302, "GitHub: the right browser")
    check("gho_" not in str(idp.rows("/logins")), "the access token is not in an error")


def last_error(name):
    return {row["name"]: row["last_error"] for row in idp.rows("/logins")}[name]


def refused(what, answer, name, reason, browser):
    status, location, body = answer
    generic = body == '{"detail":"Login failed; start again"}' and location is None
    check(status == 401 and generic and not browser.set_cookies, f"{what} is refused ({status} {body})")
    check(reason in (last_error(name) or ""), f"{what}: the operator is told ({last_error(name)})")


def check_sign_in():
    for name in ("basic", "post", "public", "es", "iss"):
        browser = Browser()
        status, location, body = browser.sign_in(f"/login/{name}")
        check((status, location, body) == (302, "/", ""), f"{name}: signed in ({status} {location} {body})")
        user = json.loads(browser.get("/me")[2])
        expected = {"sub": "alice", "login": name, "email": 'al"ice@example.com', "verified": "true", "groups": None}
        check(user == [expected], f"{name}: the session knows the user ({user})")
        session, flow = browser.set_cookies, browser.cookies
        check(list(flow) == ["sid"] and not session, f"{name}: the login cookie is gone ({list(flow)})")

    browser = Browser()
    status, location, _ = browser.get("/login/basic")
    query = dict(parse_qsl(urlsplit(location).query))
    flow = browser.set_cookies[0]
    check(
        flow.startswith("login-basic=") and flow.endswith("; Path=/; Max-Age=600; HttpOnly; SameSite=Lax"),
        "login cookie attributes",
    )
    check(query["tenant"] == "1" and query["scope"] == "openid email profile", "the provider's own query is kept")
    check(query["redirect_uri"] == f"{APP}/callback/basic", "redirect address")
    check(CLIENT_SECRET not in unquote(location) and "verifier" not in location, "no secret in the address")
    other = dict(parse_qsl(urlsplit(Browser().get("/login/basic")[1]).query))
    check(all(query[name] != other[name] for name in ("state", "nonce", "code_challenge")), "fresh values per login")
    browser.get(browser.get(location)[1])
    session = browser.set_cookies[0]
    check(session.endswith("; Path=/; Max-Age=900; HttpOnly; SameSite=Lax"), f"session cookie ({session[-60:]})")
    claims = json.loads(base64.urlsafe_b64decode(browser.cookies["sid"].split(".")[1] + "=="))
    check(claims["exp"] - claims["iat"] == 900 and claims["iss"] == "orders-app", "session claims")

    # Over https the cookies are for this host alone. The provider is not visited: its answer goes to https.
    browser = Browser()
    browser.get("/login/secure")
    cookie = browser.set_cookies[0]
    check(cookie.startswith("__Host-login-secure=") and cookie.endswith("; Secure"), "https login cookie")


def check_return_to():
    for value, expected in (
        ("/orders?id=1&x=%2F", "/orders?id=1&x=%2F"),
        ("/", "/"),
        ("https://evil.example/", "/"),
        ("//evil.example", "/"),
        ("/\\evil.example", "/"),
        ("/\t/evil.example", "/"),
        ("/a\r\nSet-Cookie: x=1", "/"),
        ("javascript:alert(1)", "/"),
        ("evil", "/"),
        ("/" + "x" * 2000, "/"),
    ):
        status, location, _ = Browser().sign_in(f"/login/basic?return_to={quote(value, safe='')}")
        check((status, location) == (302, expected), f"return to {value[:40]!r} goes to {location!r}")


def check_forged_callbacks():
    # Someone else's callback, opened in a browser that started no login, or its own.
    victim, attacker = Browser(), Browser()
    stolen = attacker.to_callback("/login/basic")
    refused("a callback in another browser", victim.get(stolen), "basic", "no login was started", victim)
    victim.get("/login/basic")
    refused("a callback for another login", victim.get(stolen), "basic", "the state is not", victim)
    check(attacker.get(stolen)[0] == 302, "the browser that started it may finish")

    browser = Browser()
    callback = browser.to_callback("/login/basic")
    flow = browser.cookies["login-basic"]
    check(browser.get(callback)[0] == 302, "the first use of a callback")
    browser = Browser()
    refused("the same callback again", browser.get(callback), "basic", "no login was started", browser)
    browser.cookies = {"login-basic": flow}
    refused("a replayed code", browser.get(callback), "basic", "refused the code: HTTP status 400 invalid", browser)

    for changed, reason in (
        ("state", "the state is not"),
        ("code", "invalid_grant"),
    ):
        browser = Browser()
        url = urlsplit(browser.to_callback("/login/basic"))
        query = dict(parse_qsl(url.query))
        answer = browser.get(f"{url.path}?{urlencode({**query, changed: 'x' + query[changed]})}")
        refused(f"a changed {changed}", answer, "basic", reason, browser)
        browser.cookies = {**browser.cookies}
        answer = browser.get(f"{url.path}?{urlencode({k: v for k, v in query.items() if k != changed})}")
        refused(f"no {changed}", answer, "basic", {"state": "the state", "code": "no code"}[changed], browser)

    browser = Browser()
    url = urlsplit(browser.to_callback("/login/basic"))
    query = dict(parse_qsl(url.query))
    answer = browser.get(f"{url.path}?{urlencode({**query, 'iss': 'https://evil.example'})}")
    refused("an answer from another provider", answer, "basic", "another issuer", browser)
    answer = browser.get(f"{url.path}?{urlencode({'error': 'access_denied', 'state': query['state']})}")
    refused("a person who says no", answer, "basic", "answered access_denied", browser)
    answer = browser.get(f"{url.path}?{urlencode({'error': 'x' + chr(10) + 'forged', 'state': query['state']})}")
    refused("a line break in the error", answer, "basic", "answered x?forged", browser)
    answer = browser.get(f"{url.path}?{urlencode({'error': 'x' * 99 + 'é', 'state': query['state']})}")
    refused("a long error cut inside a character", answer, "basic", "answered xxx", browser)
    browser = Browser()
    url = urlsplit(browser.to_callback("/login/iss"))
    query = {name: value for name, value in parse_qsl(url.query) if name != "iss"}
    refused("a missing iss", browser.get(f"{url.path}?{urlencode(query)}"), "iss", "another issuer", browser)

    # The login cookie: made up, signed with the session's own secret, for another login, or used as a session.
    made_up = json.dumps({"state": "s", "nonce": "n", "verifier": "v", "return_to": "/", "exp": 9999999999})
    for what, value in (("a made-up login cookie", hs256("x" * 40, made_up)), ("a session's", hs256(SECRET, made_up))):
        browser = Browser()
        browser.cookies = {"login-basic": value}
        refused(what, browser.get("/callback/basic?code=c&state=s"), "basic", "signature is wrong", browser)
    browser = Browser()
    url = urlsplit(browser.to_callback("/login/post"))
    browser.cookies = {"login-basic": browser.cookies["login-post"]}
    answer = browser.get(f"/callback/basic?{url.query}")
    refused("the cookie of another login", answer, "basic", "signature is wrong", browser)
    browser.cookies = {"sid": browser.cookies["login-basic"]}
    check(browser.get("/me")[0] == 401, "a login cookie is not a session")


def check_id_tokens():
    now = int(time.time())
    for what, sign, reason in (
        ("another key", lambda c: token(stranger, c), "signature is wrong"),
        ("no signature", lambda c: token(None, c, sign=lambda _: b""), "header.payload.signature"),
        ("another algorithm", lambda c: token(es, c), "algorithm is not RS256"),
        ("the client secret as key", lambda c: hs256(CLIENT_SECRET, c), "algorithm is not RS256"),
        ("another issuer", lambda c: token(rs, {**c, "iss": "https://evil.example"}), "issuer"),
        ("another audience", lambda c: token(rs, {**c, "aud": "other"}), "audience"),
        ("expiry in the past", lambda c: token(rs, {**c, "exp": now - 120}), "expired"),
        ("another nonce", lambda c: token(rs, {**c, "nonce": "x"}), "nonce"),
        ("no nonce", lambda c: token(rs, {k: v for k, v in c.items() if k != "nonce"}), "nonce"),
        (
            "another authorized party",
            lambda c: token(rs, {**c, "aud": ["orders", "other"], "azp": "other"}),
            "azp",
        ),
        ("no sub", lambda c: token(rs, {k: v for k, v in c.items() if k != "sub"}), "no sub"),
        ("no ID token", lambda c: None, "no id_token"),
        ("claims too large for a cookie", lambda c: token(rs, {**c, "email": "x" * 5000}), "does not fit"),
    ):
        StandIn.id_token = staticmethod(sign)
        browser = Browser()
        refused(f"ID token with {what}", browser.sign_in("/login/basic"), "basic", reason, browser)
    StandIn.id_token = staticmethod(lambda c: token(rs, {**c, "aud": ["orders", "x"], "azp": "orders"}))
    check(Browser().sign_in("/login/basic")[0] == 302, "several audiences, issued to us")
    StandIn.id_token = None


def check_provider_trouble():
    for name, reason in (
        ("down", "HTTP status 500"),
        ("liar", "the document is for issuer"),
        ("far", "must use https://"),
        ("odd", "expects an address"),
    ):
        browser = Browser()
        status, location, body = browser.get(f"/login/{name}")
        unavailable = '{"detail":"Login is temporarily unavailable"}'
        check((status, location, body) == (503, None, unavailable), f"provider {name}: 503 ({status} {body})")
        check(reason in last_error(name) and not browser.set_cookies, f"provider {name}: {last_error(name)}")
    StandIn.silent.add("post")
    browser, start = Browser(), time.monotonic()
    refused("a token address that never answers", browser.sign_in("/login/post"), "post", "token request", browser)
    check(time.monotonic() - start < 7, f"it is given up in time ({time.monotonic() - start:.1f} s)")
    # Signing in goes on with what was learned while the provider's document was there.
    StandIn.documents["basic"] = {"token_endpoint": "http://evil.example/"}
    check(Browser().sign_in("/login/basic")[0] == 302, "the document is not fetched for every login")
    StandIn.documents.pop("basic")


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    idp.PORT = PORT
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    provider = ThreadingHTTPServer(("127.0.0.1", 0), StandIn)
    provider.daemon_threads = True
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    StandIn.base = f"http://127.0.0.1:{provider.server_port}"
    StandIn.documents = {
        "post": {"token_endpoint_auth_methods_supported": ["client_secret_post", "private_key_jwt"]},
        "es": {"token_endpoint_auth_methods_supported": ["client_secret_post", "client_secret_basic"]},
        "iss": {"authorization_response_iss_parameter_supported": True},
        "liar": {"issuer": "https://login.example"},
        "far": {"token_endpoint": "http://login.example/token"},
        "odd": {"jwks_uri": 7},
    }
    StandIn.down.add("down")

    hub = ThreadingHTTPServer(("127.0.0.1", 0), PlainOAuth)
    hub.daemon_threads = True
    threading.Thread(target=hub.serve_forever, daemon=True).start()
    api = f"http://127.0.0.1:{hub.server_port}"
    client = "CLIENT_ID 'orders', CLIENT_SECRET '{}', SESSION session".format(CLIENT_SECRET.replace("'", "''"))
    github = (
        f"PROVIDER github, AUTHORIZE_URL '{api}/authorize', TOKEN_URL '{api}/token', USER_URL '{api}/user', "
        f"EMAILS_URL '{api}/user/emails'"
    )
    basic = f"ISSUER '{StandIn.base}/basic'"

    sql = f"CREATE AUTH session AS JWT (SECRET '{SECRET}', ISSUER 'orders-app', COOKIE 'sid');\n"
    for name in ("basic", "post", "public", "es", "iss", "secure", "down", "liar", "far", "odd"):
        secret = "" if name == "public" else "CLIENT_SECRET '{}', ".format(CLIENT_SECRET.replace("'", "''"))
        app = "https://app.example" if name == "secure" else APP
        sql += (
            f"CREATE LOGIN {name} AT '/login/{name}' (ISSUER '{StandIn.base}/{name}', CLIENT_ID 'orders', {secret}"
            f"CALLBACK '{app}/callback/{name}', SESSION session, EXPIRES 900"
            f"{', ALGORITHM ES256' if name == 'es' else ''});\n"
        )
    sql += f"""
CREATE TABLE members AS SELECT 583231 AS github_id, 'admin' AS role;
CREATE LOGIN hub AT '/login/hub' ({github}, {client}, CALLBACK '{APP}/callback/hub');
CREATE LOGIN members AT '/login/members' ({github}, {client}, CALLBACK '{APP}/callback/members',
  ALLOW (SELECT role FROM members WHERE github_id = $claims_sub));
CREATE LOGIN general AT '/login/general' (AUTHORIZE_URL '{api}/authorize', TOKEN_URL '{api}/token',
  USER_URL '{api}/deep', SUBJECT 'data.id', CLAIMS 'data.username AS username', {client},
  CALLBACK '{APP}/callback/general');
CREATE LOGIN allowed AT '/login/allowed' ({basic}, {client}, CALLBACK '{APP}/callback/allowed',
  ALLOW (SELECT 'x' AS role WHERE $claims_sub = 'alice' AND $claims_email_verified = 'true'));
CREATE LOGIN not_allowed AT '/login/not_allowed' ({basic}, {client}, CALLBACK '{APP}/callback/not_allowed',
  ALLOW (SELECT 'x' AS role WHERE $claims_sub = 'bob'));
CREATE LOGIN recased AT '/login/recased' ({github}, {client}, CALLBACK '{APP}/callback/recased',
  ALLOW (SELECT 'ours' AS "UserName", NULL AS "EMAIL" WHERE $claims_username = 'octocat'));
CREATE ROUTE who GET '/who' REQUIRE session AS SELECT $claims_sub AS sub, $claims_login AS login,
  $claims_email AS email, $claims_email_verified AS verified, $claims_username AS username, $claims_role AS role;
CREATE ROUTE me GET '/me' REQUIRE session AS SELECT $claims_sub AS sub, $claims_login AS login,
  $claims_email AS email, $claims_email_verified AS verified, $claims_groups AS groups;
CREATE ROUTE logins GET '/logins' AS SELECT name, last_error FROM quackapi_logins();
SELECT * FROM quackapi_serve({PORT}, host := '127.0.0.1', access_log := false, http_client := 'httplib');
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
        check_sign_in()
        check_return_to()
        check_forged_callbacks()
        check_id_tokens()
        check_plain_oauth()
        check_provider_trouble()
        # Row policies rewrite handlers; a login must still work. Runs last: they also rule out /logins.
        process.stdin.write(
            "CREATE TABLE notes AS SELECT 1 AS id, 'alice' AS owner;\n"
            "CREATE ROW ACCESS POLICY own AS (owner VARCHAR) RETURNS BOOLEAN USING (owner = $claims_sub);\n"
            "ALTER TABLE notes ADD ROW ACCESS POLICY own ON (owner);\n"
            "CREATE ROUTE ready GET '/ready' AS SELECT 1 AS ready;\n"
        )
        process.stdin.flush()
        while idp.request("/ready")[0] == 404 and time.monotonic() < deadline + 30:
            time.sleep(0.05)
        check(Browser().sign_in("/login/basic")[:2] == (302, "/"), "signing in with a row policy in the database")
        process.stdin.write(".exit\n")
        process.stdin.flush()
        check(process.wait(timeout=20) == 0, "clean exit")
    finally:
        if process.poll() is None:
            process.kill()
    if failures:
        raise SystemExit("\n".join(["", f"{len(failures)} failed:"] + failures))
    print("browser login checks passed")


if __name__ == "__main__":
    main()
