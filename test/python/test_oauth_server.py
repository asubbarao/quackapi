"""Check CREATE AUTH ... AS OAUTH SERVER: quackapi signs AI assistants in itself.

The official MCP client goes the whole way, from a 401 at /mcp to a tool's answer, with a browser that fills in the form.
Then come the attacks: used codes, wrong verifiers, other addresses, tokens for other servers, stolen refresh tokens,
forged consent, and what a stranger can put on the consent page.

Usage: uv run --with cryptography --with mcp==2.4.1 python test/python/test_oauth_server.py
           DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import asyncio
import base64
import hashlib
import html
import http.client
import json
import re
import secrets
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qsl, urlencode, urlsplit

import httpx2
from mcp import Client
from mcp.client.auth import AuthorizationCodeResult, OAuthClientProvider
from mcp.client.streamable_http import streamable_http_client
from mcp.shared.auth import OAuthClientMetadata

from test_browser_login import CLIENT_SECRET, PlainOAuth
from test_identity_provider import b64, check, failures
from test_mcp_sign_in import Memory, free_port

HERE = "http://127.0.0.1:1/callback"
FORM = "application/x-www-form-urlencoded"
binary = extension = ""


def challenge(verifier):
    return b64(hashlib.sha256(verifier.encode()).digest())


class Site:
    """One server, and what a program or a browser can do with it."""

    def __init__(self, port):
        self.port, self.base = port, f"http://127.0.0.1:{port}"
        self.cookies = {}

    def browser(self):
        return Site(self.port)

    def request(self, method, path, body=None, headers=None):
        parts = urlsplit(path)
        connection = http.client.HTTPConnection(parts.netloc or f"127.0.0.1:{self.port}", timeout=30)
        headers = dict(headers or {})
        if self.cookies:
            headers.setdefault("Cookie", "; ".join(f"{name}={value}" for name, value in self.cookies.items()))
        try:
            target = parts.path + (f"?{parts.query}" if parts.query else "")
            connection.request(method, target, body, headers)
            response = connection.getresponse()
            text = response.read().decode()
        finally:
            connection.close()
        for cookie in response.headers.get_all("Set-Cookie") or []:
            name, _, value = cookie.split(";")[0].partition("=")
            self.cookies.pop(name, None)
            if "Max-Age=0" not in cookie:
                self.cookies[name] = value
        return response.status, response.headers, text

    def post(self, path, fields, **headers):
        headers = {"Content-Type": FORM, **{name.replace("_", "-"): value for name, value in headers.items()}}
        return self.request("POST", path, urlencode(fields), headers)

    def rows(self, path):
        return json.loads(self.request("GET", path)[2])

    def register(self, uris=(HERE,), name="Test assistant", **changes):
        body = json.dumps({"client_name": name, "redirect_uris": list(uris), **changes})
        return self.request("POST", "/oauth/register", body, {"Content-Type": "application/json"})

    def client(self, **options):
        return json.loads(self.register(**options)[2])["client_id"]

    def authorize(self, client, verifier="v" * 43, **changes):
        query = {
            "response_type": "code",
            "client_id": client,
            "redirect_uri": HERE,
            "state": "st&te",
            "code_challenge": challenge(verifier),
            "code_challenge_method": "S256",
            "resource": self.base + "/mcp",
            **changes,
        }
        query = {name: value for name, value in query.items() if value is not None}
        return self.request("GET", "/oauth/authorize?" + urlencode(query))

    def page(self, client, **changes):
        """The consent page, and the fields of its form."""
        status, headers, text = self.authorize(client, **changes)
        while status in (302, 303):
            status, headers, text = self.request("GET", headers["Location"])
        return status, headers, text, form_of(text)

    def allow(self, client, user="ann", password="ann-pw", **changes):
        """Sign in and say yes. The query of the address that the browser is sent to."""
        status, _, text, fields = self.page(client, **changes)
        assert status == 200, text
        status, headers, text = self.post(
            "/oauth/consent",
            {**fields, "username": user, "password": password, "answer": "allow"},
            Origin=self.base,
        )
        assert status == 303, (status, text)
        return dict(parse_qsl(urlsplit(headers["Location"]).query))

    def exchange(self, client, code, verifier="v" * 43, **changes):
        fields = {
            "grant_type": "authorization_code",
            "client_id": client,
            "code": code,
            "code_verifier": verifier,
            "redirect_uri": HERE,
            "resource": self.base + "/mcp",
            **changes,
        }
        fields = {name: value for name, value in fields.items() if value is not None}
        status, headers, text = self.post("/oauth/token", fields)
        return status, json.loads(text), headers

    def tokens(self, client=None, **changes):
        client = client or self.client()
        status, body, _ = self.exchange(client, self.browser().allow(client, **changes)["code"])
        assert status == 200, body
        return client, body

    def refresh(self, client, token, **changes):
        fields = {"grant_type": "refresh_token", "client_id": client, "refresh_token": token, **changes}
        status, _, text = self.post("/oauth/token", fields)
        return status, json.loads(text)

    def get(self, path, token):
        status, _, text = self.request("GET", path, headers={"Authorization": f"Bearer {token}"})
        return status, json.loads(text)

    def tool(self, name, token):
        body = json.dumps({"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": name}})
        headers = {"Content-Type": "application/json", "Authorization": f"Bearer {token}"}
        return self.request("POST", "/mcp", body, headers)

    def alive(self, after):
        check(self.request("GET", "/open")[0] == 200, f"the server is fine after {after}")


def form_of(text):
    return {
        name: html.unescape(value) for name, value in re.findall(r'type="hidden" name="(\w+)" value="([^"]*)"', text)
    }


@contextmanager
def server(sql, port=None, database=":memory:", **options):
    port = port or free_port()
    more = "".join(f", {name} := {value}" for name, value in options.items())
    script = f"""
LOAD '{extension}';
{sql.replace('$BASE', f'http://127.0.0.1:{port}')}
SELECT * FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', block := true{more});
"""
    process = subprocess.Popen(
        [binary, "-unsigned", "-bail", str(database), "-c", script],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    lines = []
    reader = threading.Thread(target=lambda: lines.extend(process.stderr), daemon=True)
    reader.start()
    site = Site(port)
    site.errors = lines
    try:
        deadline = time.monotonic() + 30
        while True:
            try:
                site.request("GET", "/healthz")
                break
            except OSError:
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("the server did not start: " + "".join(lines))
                time.sleep(0.05)
        yield site
    finally:
        process.kill()
        process.wait()


TABLES = """
CREATE TABLE users AS SELECT * FROM (VALUES
  ('ann', quackapi_hash_password('ann-pw'), 'orders:read orders:write'),
  ('bob', quackapi_hash_password('bob-pw'), NULL),
  ('eve', quackapi_hash_password('eve-pw'), 'orders:read')) t(name, hash, scope);
CREATE TABLE orders AS SELECT * FROM (VALUES (1, 'ann'), (2, 'bob')) t(id, customer);
"""
ROUTES = """
CREATE AUTH people AS BASIC (SELECT hash, scope, 'x' || name AS nick FROM users WHERE name = $username);
CREATE AUTH assistants AS OAUTH SERVER (ISSUER '$BASE', USERS people);
CREATE ROW ACCESS POLICY own AS (customer VARCHAR) RETURNS BOOLEAN USING (customer = $claims_sub);
ALTER TABLE orders ADD ROW ACCESS POLICY own ON (customer);
CREATE ROUTE my_orders GET '/orders' REQUIRE assistants MCP TOOL 'Your orders' AS SELECT * FROM orders;
CREATE ROUTE write_order GET '/write' REQUIRE assistants SCOPE 'orders:write' MCP TOOL 'Order something'
  AS SELECT $claims_sub AS who, $claims_scope AS scope, $claims_nick AS nick;
CREATE ROUTE read_order GET '/read' REQUIRE assistants SCOPE 'orders:read' MCP TOOL 'Read one' AS SELECT 1 AS ok;
"""
# Not covered by the row policy, so on a table of their own.
OPEN = """
CREATE ROUTE open GET '/open' AS SELECT 1 AS ok;
CREATE ROUTE grants GET '/grants' AS SELECT grant_id, "user", client_name, scope FROM quackapi_oauth_grants();
CREATE ROUTE clients GET '/clients' AS SELECT client_id, name FROM quackapi_oauth_clients();
CREATE ROUTE revoke POST '/revoke/:id' AS SELECT quackapi_revoke_oauth_grant($id) AS revoked;
"""


# ----- The official client ------------------------------------------------------------------------------------------


async def assistant(site, tools, user, scope=None, document=None, expire=False):
    """Connect with the official client. Its answers, how often a person had to agree, and what it stored."""
    landed, visits = {}, []

    async def visit(url):
        visits.append(dict(parse_qsl(urlsplit(url).query)))

        def browse():
            browser = site.browser()
            status, headers, text = browser.request("GET", url)
            while status in (302, 303):
                status, headers, text = browser.request("GET", headers["Location"])
            fields = {**form_of(text), "username": user, "password": f"{user}-pw", "answer": "allow"}
            status, headers, text = browser.post("/oauth/consent", fields, Origin=site.base)
            assert status == 303, (status, text)
            return headers["Location"]

        landed.clear()
        landed.update(parse_qsl(urlsplit(await asyncio.to_thread(browse)).query))

    async def callback():
        return AuthorizationCodeResult(code=landed["code"], state=landed["state"], iss=landed["iss"])

    memory = Memory()
    login = OAuthClientProvider(
        server_url=site.base + "/mcp",
        client_metadata=OAuthClientMetadata(client_name="Official", redirect_uris=[HERE], scope=scope),
        storage=memory,
        redirect_handler=visit,
        callback_handler=callback,
        **({"client_metadata_url": document} if document else {}),
    )
    http_client = httpx2.AsyncClient(auth=login, trust_env=False, timeout=30)
    async with Client(streamable_http_client(site.base + "/mcp", http_client=http_client)) as client:
        answers = []
        for tool in tools:
            if expire and answers:
                login.context.token_expiry_time = 1
            result = await client.call_tool(tool, {})
            answers.append(result.content[0].text)
    return answers, visits, memory


def check_official_client(site):
    answers, visits, memory = asyncio.run(assistant(site, ["my_orders", "write_order"], "ann"))
    check(
        json.loads(answers[0]) == [{"id": 1, "customer": "ann"}], f"the official client sees ann's orders ({answers})"
    )
    check(json.loads(answers[1])[0]["who"] == "ann", "and a tool that needs a scope")
    check(len(visits) == 1 and visits[0]["resource"] == site.base + "/mcp", f"after one consent ({visits})")
    check(memory.client.client_id.startswith("client-"), "it registered itself")
    check(memory.tokens.refresh_token and memory.tokens.scope == "orders:read orders:write", "with both scopes")

    answers, visits, memory = asyncio.run(assistant(site, ["my_orders", "my_orders"], "bob", expire=True))
    check(len(visits) == 1 and '"bob"' in answers[1], f"it renews its token without asking again ({answers})")
    grant = [row for row in site.rows("/grants") if row["user"] == "bob"]
    check(len(grant) == 1 and grant[0]["client_name"] == "Official", f"the grant is listed ({grant})")

    # Fewer scopes than the tool needs: the client is told which, and asks its user for them.
    client, tokens = site.tokens(scope="orders:read")
    check(tokens["scope"] == "orders:read", "a client can ask for less")
    status, headers, text = site.tool("write_order", tokens["access_token"])
    asked = headers["WWW-Authenticate"] or ""
    check(
        status == 403
        and 'error="insufficient_scope"' in asked
        and 'scope="orders:read orders:write"' in asked
        and f'resource_metadata="{site.base}/.well-known/oauth-protected-resource/mcp"' in asked,
        f"a missing scope is asked for ({status} {asked})",
    )
    _, tokens = site.tokens(user="eve", password="eve-pw")
    check(tokens["scope"] == "orders:read", "nobody can give away a scope they do not have")
    status, _, text = site.tool("write_order", tokens["access_token"])
    check(status == 200 and "Not enough permissions" in text, "and then there is nothing to ask for")
    check(site.get("/write", tokens["access_token"])[0] == 403, "the route itself refuses as well")
    _, tokens = site.tokens(user="bob", password="bob-pw")
    check(
        tokens["scope"] == "" and site.get("/read", tokens["access_token"])[0] == 403, "no scopes, no access to scopes"
    )


def check_metadata(site):
    status, headers, text = site.request("GET", "/.well-known/oauth-authorization-server")
    metadata = json.loads(text)
    check(status == 200 and metadata["issuer"] == site.base, "server metadata")
    check(metadata["code_challenge_methods_supported"] == ["S256"], "PKCE is announced, S256 only")
    check(metadata["scopes_supported"] == ["orders:read", "orders:write"], "with the scopes of the tools")
    check(metadata["authorization_response_iss_parameter_supported"] is True, "and iss in the answer")
    resource = json.loads(site.request("GET", "/.well-known/oauth-protected-resource/mcp")[2])
    check(
        resource["resource"] == site.base + "/mcp" and resource["authorization_servers"] == [site.base],
        "the resource names this server as its own authorization server",
    )
    check(site.request("PUT", "/oauth/token", "x")[0] == 405, "other methods are refused")
    preflight = site.request(
        "OPTIONS",
        "/oauth/token",
        headers={"Origin": "https://inspector.example", "Access-Control-Request-Method": "POST"},
    )
    check(
        preflight[0] == 204 and preflight[1]["Access-Control-Allow-Origin"] == "https://inspector.example",
        "an assistant in a listed web page can get tokens",
    )


# ----- Attacks ------------------------------------------------------------------------------------------------------


def check_codes(site):
    client = site.client()
    landed = site.browser().allow(client)
    check(landed["state"] == "st&te" and landed["iss"] == site.base, "the answer has state and iss")
    status, tokens, headers = site.exchange(client, landed["code"])
    check(status == 200 and headers["Cache-Control"] == "no-store", "a code gives tokens")
    check(site.get("/orders", tokens["access_token"])[0] == 200, "that work")
    status, body, _ = site.exchange(client, landed["code"], verifier="w" * 43)
    check(status == 400 and site.get("/orders", tokens["access_token"])[0] == 200, "a used code without the verifier")
    status, body, _ = site.exchange(client, landed["code"])
    check(status == 400 and body["error"] == "invalid_grant", "a code works once")
    check(site.get("/orders", tokens["access_token"])[0] == 401, "a second use ends what the first one gave")
    check(site.refresh(client, tokens["refresh_token"])[0] == 400, "the refresh token too")

    other = site.client()
    for what, who, changes, error in (
        ("a wrong verifier", client, {"verifier": "w" * 43}, "invalid_grant"),
        ("no verifier", client, {"verifier": None}, "invalid_grant"),
        ("the challenge as verifier", client, {"verifier": challenge("v" * 43)}, "invalid_grant"),
        ("another client", other, {}, "invalid_grant"),
        ("another redirect address", client, {"redirect_uri": "http://127.0.0.1:2/callback"}, "invalid_grant"),
    ):
        code = site.browser().allow(client)["code"]
        status, body, _ = site.exchange(who, code, **changes)
        check(status == 400 and body["error"] == error, f"a code with {what} ({body})")
        check(site.exchange(client, code)[0] == 400, f"a code with {what} is used up")
    code = site.browser().allow(client)["code"]
    status, body, _ = site.exchange(client, code, resource="https://other.example/mcp")
    check(body["error"] == "invalid_target", "a code for another resource")
    check(
        site.exchange(client, code, redirect_uri=None, resource=site.base.upper().replace("HTTP", "http") + "/mcp")[0]
        == 200,
        "OAuth 2.1 clients leave out redirect_uri, and hosts ignore case",
    )
    status, body, headers = site.exchange(client, "x", client_secret="s")
    check(status == 401 and body["error"] == "invalid_client", "a client with a secret is not one of ours")
    status, _, text = site.post("/oauth/token", {"grant_type": "password", "client_id": client, "username": "ann"})
    check(json.loads(text)["error"] == "unsupported_grant_type", "no password grant")

    # A hundred at once: one wins, and the others end it.
    code = site.browser().allow(client)["code"]
    with ThreadPoolExecutor(32) as pool:
        answers = list(pool.map(lambda _: site.exchange(client, code), range(100)))
    check(sum(answer[0] == 200 for answer in answers) <= 1, "one code, a hundred clients: at most one gets tokens")
    check(all(site.get("/orders", a[1]["access_token"])[0] == 401 for a in answers if a[0] == 200), "which are ended")
    site.alive("races for a code")


def check_changes_under_way():
    """The user or the scheme changes between the yes and the code's exchange."""
    sql = (
        TABLES
        + """
CREATE AUTH people AS BASIC (SELECT hash, scope FROM users WHERE name = $username);
CREATE AUTH others AS BASIC (SELECT hash, scope FROM users WHERE name = $username);
CREATE AUTH assistants AS OAUTH SERVER (ISSUER '$BASE', USERS people);
CREATE ROUTE read_order GET '/read' REQUIRE assistants SCOPE 'orders:read' MCP TOOL 'Read one' AS SELECT 1 AS ok;
CREATE ROUTE sql POST '/sql' AS $sql;
"""
        + OPEN
    )
    with server(sql) as site:
        client = site.client()

        def after(change, user="ann"):
            code = site.browser().allow(client, user=user, password=f"{user}-pw")["code"]
            body = json.dumps({"sql": change})
            status, _, text = site.request("POST", "/sql", body, {"Content-Type": "application/json"})
            assert status == 200, text
            return site.exchange(client, code)[:2]

        status, body = after("SELECT 1")
        check(status == 200, f"nothing changed ({body})")
        status, body = after("UPDATE users SET scope = 'other' WHERE name = 'ann'")
        check((status, body.get("scope")) == (200, ""), f"a scope that was taken away ({body})")
        for what, change, user in (
            ("a new password", "UPDATE users SET hash = quackapi_hash_password('new') WHERE name = 'ann'", "ann"),
            ("a user who is gone", "DELETE FROM users WHERE name = 'eve'", "eve"),
            (
                "other users",
                f"CREATE OR REPLACE AUTH assistants AS OAUTH SERVER (ISSUER '{site.base}', USERS others)",
                "bob",
            ),
        ):
            status, body = after(change, user)
            check((status, body.get("error")) == (400, "invalid_grant"), f"{what} before the exchange ({body})")
        check(after("SELECT 1", "bob")[0] == 200, "the replaced scheme works")
        site.alive("changes under way")


def check_refresh(site):
    client, first = site.tokens()
    status, second = site.refresh(client, first["refresh_token"])
    check(status == 200 and second["refresh_token"] != first["refresh_token"], "a refresh token is replaced")
    check(site.get("/orders", second["access_token"])[0] == 200, "and the new access token works")
    status, body = site.refresh(client, second["refresh_token"], scope="orders:read")
    check(status == 200 and body["scope"] == "orders:read", "a refresh can ask for less")
    check(site.get("/write", body["access_token"])[0] == 403, "and gets less")
    status, third = site.refresh(client, body["refresh_token"], scope="orders:read admin")
    check(status == 400 and third["error"] == "invalid_scope", "but not for more")
    status, third = site.refresh(client, body["refresh_token"])
    check(status == 200 and third["scope"] == "orders:read orders:write", "what the user allowed stays")
    check(site.refresh(site.client(), third["refresh_token"])[0] == 400, "another client cannot use it")
    status, body = site.refresh(client, first["refresh_token"])
    check(status == 400 and body["error"] == "invalid_grant", "an old refresh token is refused")
    check(site.refresh(client, third["refresh_token"])[0] == 400, "and ends the new one: somebody has a copy")
    check(site.get("/orders", third["access_token"])[0] == 401, "with its access token")
    for bad in ("", ".", "a.b", "x" * 5000, "é.é", first["access_token"]):
        check(site.refresh(client, bad)[0] == 400, f"refresh token {bad[:10]!r}")

    client, tokens = site.tokens()
    with ThreadPoolExecutor(32) as pool:
        answers = list(pool.map(lambda _: site.refresh(client, tokens["refresh_token"]), range(100)))
    check(sum(answer[0] == 200 for answer in answers) <= 1, "one refresh token, a hundred uses: at most one works")
    site.alive("races for a refresh token")


def check_tokens(site):
    client, tokens = site.tokens()
    access = tokens["access_token"]
    header, payload, signature = access.split(".")
    claims = json.loads(base64.urlsafe_b64decode(payload + "=="))
    check(claims["aud"] == site.base + "/mcp" and claims["iss"] == site.base, "the token names its resource and issuer")
    check(claims["exp"] - claims["iat"] == 600 and "nick" not in claims, "lives ten minutes, and says little")
    status, rows = site.get("/write", access)
    check(
        rows == [{"who": "ann", "scope": "orders:read orders:write", "nick": "xann"}],
        f"claims reach the handler ({rows})",
    )
    none, listed = b64(b'{"alg":"none"}'), b64(b'{"grant_id":[1]}')
    more = b64(json.dumps({**claims, "scope": "admin", "sub": "bob"}).encode())
    late = b64(json.dumps({**claims, "exp": claims["exp"] + 9999}).encode())
    for what, bad in {
        "without a signature": f"{none}.{payload}.",
        "for someone else": f"{header}.{more}.{signature}",
        "that lives longer": f"{header}.{late}.{signature}",
        "with another header": f"{none}.{payload}.{signature}",
        "in two parts": f"{header}.{payload}",
        "of nothing": "..",
        "that is no text": f"{header}.{b64(bytes([255, 254]))}.{signature}",
        "with a list for an ID": f"{header}.{listed}.{signature}",
        "that refreshes": tokens["refresh_token"],
    }.items():
        status, headers, _ = site.tool("my_orders", bad)
        check(status == 401 and "invalid_token" in headers["WWW-Authenticate"], f"a token {what}")
        check(site.get("/orders", bad)[0] == 401, f"a token {what}, at the route")

    client, tokens = site.tokens()
    site.post("/oauth/revoke", {"token": tokens["refresh_token"], "client_id": site.client()})
    check(site.get("/orders", tokens["access_token"])[0] == 200, "another client cannot revoke a token")
    status, _, _ = site.post("/oauth/revoke", {"token": tokens["refresh_token"], "client_id": client})
    check(status == 200 and site.get("/orders", tokens["access_token"])[0] == 401, "revoking ends the access token")
    check(site.post("/oauth/revoke", {"token": "unknown", "client_id": client})[0] == 200, "an unknown token is fine")
    client, tokens = site.tokens()
    site.post("/oauth/revoke", {"token": tokens["access_token"], "client_id": client})
    check(site.refresh(client, tokens["refresh_token"])[0] == 400, "revoking an access token ends the grant")
    client, tokens = site.tokens()
    grant = json.loads(base64.urlsafe_b64decode(tokens["access_token"].split(".")[1] + "=="))["grant_id"]
    check(json.loads(site.request("POST", f"/revoke/{grant}")[2]) == [{"revoked": True}], "the operator can revoke")
    check(site.get("/orders", tokens["access_token"])[0] == 401, "at once")
    check(json.loads(site.request("POST", f"/revoke/{grant}")[2]) == [{"revoked": False}], "and once")
    everything = json.dumps(site.rows("/grants"))
    check(tokens["refresh_token"].split(".")[1] not in everything, "no token in the listing")


def check_authorize(site):
    client = site.client()
    for what, changes in {
        "an unknown client": {"client_id": "client-unknown"},
        "another redirect address": {"redirect_uri": "https://evil.example/callback"},
        "a longer redirect address": {"redirect_uri": HERE + "/more"},
        "a redirect address with a query": {"redirect_uri": HERE + "?x=1"},
        "another loopback name": {"redirect_uri": HERE.replace("127.0.0.1", "localhost")},
        "a script for an address": {"redirect_uri": "javascript:alert(1)"},
    }.items():
        status, headers, text = site.browser().authorize(client, **changes)
        check(status == 400 and not headers["Location"] and "evil" not in text, f"{what}: no redirect")
    for what, changes, error in (
        ("no PKCE", {"code_challenge": None, "code_challenge_method": None}, "invalid_request"),
        ("plain PKCE", {"code_challenge_method": "plain"}, "invalid_request"),
        ("another resource", {"resource": "https://other.example/mcp"}, "invalid_target"),
        ("the implicit flow", {"response_type": "token"}, "unsupported_response_type"),
    ):
        status, headers, text = site.browser().authorize(client, **changes)
        link = html.unescape(re.search(r'href="([^"]*)"', text).group(1))
        check(status == 400 and not headers["Location"] and f"error={error}&" in link, f"{what}: a link, no redirect")
    check(
        site.browser().authorize(client, redirect_uri=HERE.replace(":1/", ":54321/"))[0] == 303,
        "a program on this computer can listen on any port",
    )
    status, _, _ = site.request("GET", f"/oauth/authorize?client_id={client}&client_id={client}")
    check(status == 400, "a parameter that comes twice")
    status, headers, _ = site.authorize(client)
    check(status == 303 and "HttpOnly; SameSite=Lax" in headers["Set-Cookie"], "the browser gets a cookie")
    for query in ("%ff=1", "client_id=%00", "a" * 9000, "client_id=" + "%F0%9F%98%80" * 100, "&&&=&="):
        check(site.request("GET", "/oauth/authorize?" + query)[0] in (400, 414), f"query {query[:14]}")
    site.alive("odd queries")


def check_registration(site):
    for what, uris in {
        "plain http": ["http://assistant.example/cb"],
        "a script": ["javascript:alert(1)"],
        "an app's own scheme": ["cursor://callback"],
        "a fragment": ["https://a.example/cb#x"],
        "a password": ["https://good.example@evil.example/cb"],
        "a line break": ["https://a.example/cb\r\nX: y"],
        "letters outside ASCII": ["https://exämple.com/cb"],
        "a quote": ['https://a.example/"><script>'],
        "a number": [1],
        "one bad of two": ["https://a.example/cb", "http://a.example/cb"],
        "none": [],
        "too many": [f"https://a.example/{i}" for i in range(11)],
    }.items():
        status, _, text = site.register(uris)
        check(status == 400 and json.loads(text)["error"] == "invalid_redirect_uri", f"redirect address: {what}")
    for body in ("", "[]", "{", '"x"', "null", '{"redirect_uris":{}}', "\xff"):
        status, _, _ = site.request(
            "POST", "/oauth/register", body.encode("latin-1"), {"Content-Type": "application/json"}
        )
        check(status == 400, f"registration {body!r}")
    status, _, text = site.register(token_endpoint_auth_method="client_secret_post", grant_types=["implicit"])
    answer = json.loads(text)
    check(
        status == 201 and answer["token_endpoint_auth_method"] == "none" and "client_secret" not in answer, "no secrets"
    )
    site.alive("odd registrations")


def check_consent(site):
    hostile = 'Bank"><script>alert(1)</script>\u202egnp.\u200b\n' + "x" * 500
    client = site.client(name=hostile, uris=["https://evil.example/cb?a=b&c=d", "https://evil.example/cb"])
    status, headers, text, fields = site.page(client, redirect_uri="https://evil.example/cb")
    check(status == 200 and "<script" not in text and "&lt;script&gt;" in text, "a hostile name is text")
    check(
        "\u202e" not in text and "\u200b" not in text and "x" * 80 not in text, "without hidden characters, and short"
    )
    check(
        "sent to <strong>evil.example</strong>" in text and "Nobody has checked" in text, "the page says where it goes"
    )
    policy = headers["Content-Security-Policy"]
    check(
        "frame-ancestors 'none'" in policy and "default-src 'none'" in policy and headers["X-Frame-Options"] == "DENY",
        "no other page can frame it, and nothing runs in it",
    )
    style = re.search("<style>(.*?)</style>", text, re.S).group(1)
    digest = base64.b64encode(hashlib.sha256(style.encode()).digest()).decode()
    check(f"'sha256-{digest}'" in policy, "its own style is allowed")
    name = json.loads(site.register(name="Cla" + "u\u0308" + "\u0301" * 60 + "de")[2])["client_name"]
    check(name == "Clau\u0308\u0301de", f"accents cannot pile up over the page ({name!a})")
    _, _, text, _ = site.browser().page(site.client())
    check("<strong>this computer</strong>" in text, "a program on this computer comes with a warning")

    yes = {"username": "ann", "password": "ann-pw", "answer": "allow"}
    client = site.client()
    browser = site.browser()
    _, _, _, fields = browser.page(client)
    for what, who, body, headers in (
        ("without the page's token", browser, {**fields, "form_token": ""}, {}),
        (
            "with another page's token",
            browser,
            {**fields, "form_token": site.browser().page(client)[3]["form_token"]},
            {},
        ),
        ("from another site", browser, fields, {"Origin": "https://evil.example"}),
        ("from a frame without an origin", browser, fields, {"Origin": "null"}),
        ("across sites", browser, fields, {"Sec-Fetch-Site": "cross-site"}),
        ("from another browser", site.browser(), fields, {}),
        ("from another browser of its own", (lambda b: (b.page(client), b)[1])(site.browser()), fields, {}),
        ("for another request", browser, {**fields, "request": "x" * 43}, {}),
    ):
        status, answer, _ = who.post("/oauth/consent", {**body, **yes}, **headers)
        check(status in (400, 403) and not answer["Location"], f"consent {what} ({status})")
    status, answer, text = browser.post("/oauth/consent", {**fields, **yes, "password": "wrong"})
    check(status == 403 and "is wrong" in text and form_of(text) == fields, "a wrong password can be tried again")
    check(browser.post("/oauth/consent", {**fields, **yes, "username": "ann:x"})[0] == 403, "a name with a colon")
    check(browser.post("/oauth/consent", {**fields, **yes, "username": "nobody"})[0] == 403, "an unknown name")
    check(browser.post("/oauth/consent", {**fields, **yes})[0] == 303, "and the right one works")
    check(browser.post("/oauth/consent", {**fields, **yes})[0] == 400, "a form counts once")
    _, _, _, fields = browser.page(client)
    status, answer, _ = browser.post("/oauth/consent", {**fields, "answer": "deny"})
    query = dict(parse_qsl(urlsplit(answer["Location"]).query))
    check(
        status == 303 and query == {"error": "access_denied", "state": "st&te", "iss": site.base}, f"no is no ({query})"
    )
    site.alive("forged forms")


def check_limits():
    with server(TABLES + ROUTES + OPEN) as site:
        with ThreadPoolExecutor(8) as pool:
            answers = list(pool.map(lambda _: site.register(), range(40)))
        limited = [headers for status, headers, _ in answers if status == 429]
        check(
            len(limited) == 20 and all(int(h["Retry-After"]) <= 61 for h in limited),
            f"registration is limited ({len(limited)})",
        )
        client = json.loads(next(text for status, _, text in answers if status == 201))["client_id"]
        browser = site.browser()
        _, _, _, fields = browser.page(client)
        statuses = [
            browser.post("/oauth/consent", {**fields, "username": "ann", "password": str(i), "answer": "allow"})[0]
            for i in range(12)
        ]
        check(statuses == [403] * 10 + [429] * 2, f"guessing a password is limited ({statuses})")
        right = {**fields, "username": "ann", "password": "ann-pw", "answer": "allow"}
        check(browser.post("/oauth/consent", right)[0] == 429, "also for the right one")
        statuses = {site.browser().authorize(client)[0] for _ in range(70)}
        check(statuses == {303, 429}, f"starting sign-ins is limited ({statuses})")
        site.alive("the limits")


# ----- Restarts, users that change, other users -----------------------------------------------------------------------


def check_restart(directory):
    database, port = Path(directory) / "app.db", free_port()
    with server(TABLES + ROUTES + OPEN + "FROM quackapi_save();", port, database) as site:
        client, tokens = site.tokens()
        client_eve, eve = site.tokens(user="eve", password="eve-pw")
        _, gone = site.tokens(client)
        site.refresh(client, gone["refresh_token"])
        site.refresh(client, gone["refresh_token"])  # reused: revoked
        kept = site.client()
    for name in ("app.db", "app.db.wal"):
        content = (Path(directory) / name).read_bytes() if (Path(directory) / name).exists() else b""
        for secret in (
            tokens["refresh_token"].split(".")[0],
            tokens["refresh_token"].split(".")[1],
            tokens["access_token"].split(".")[2],
        ):
            check(secret.encode() not in content, f"no token in {name}")
    change = "UPDATE users SET hash = quackapi_hash_password('new') WHERE name = 'eve';"
    with server(change + "FROM quackapi_restore();", port, database) as site:
        check(site.get("/orders", tokens["access_token"])[0] == 200, "a restart does not sign anyone out")
        check(len(site.rows("/grants")) == 2, f"revoked grants stay revoked ({site.rows('/grants')})")
        status, renewed = site.refresh(client, tokens["refresh_token"])
        check(status == 200 and site.get("/orders", renewed["access_token"])[0] == 200, "refresh tokens still work")
        check(site.browser().allow(kept)["code"], "and so do registered clients")
        check(site.refresh(client_eve, eve["refresh_token"])[0] == 400, "a new password ends what the old one allowed")
        check(site.get("/orders", eve["access_token"])[0] == 401, "with the access token")
    with server("DELETE FROM users WHERE name = 'ann'; FROM quackapi_restore();", port, database) as site:
        check(site.refresh(client, renewed["refresh_token"])[0] == 400, "a user who is gone cannot go on")
    with server("DROP TABLE users; FROM quackapi_restore();", port, database) as site:
        browser = site.browser()
        _, _, _, fields = browser.page(kept)
        status, _, text = browser.post(
            "/oauth/consent", {**fields, "username": "a", "password": "b", "answer": "allow"}
        )
        check(
            status == 503 and "users" not in text and "SELECT" not in text,
            f"a broken users query says nothing ({status})",
        )
        site.alive("a broken users query")

    # The same database behind another address is another resource.
    with server(
        "FROM quackapi_restore(); CREATE OR REPLACE AUTH assistants AS OAUTH SERVER "
        "(ISSUER 'https://orders.example', USERS people);",
        port,
        database,
    ) as site:
        check(site.get("/orders", renewed["access_token"])[0] == 401, "a token for another address is refused")
        status, headers, _ = site.authorize(kept, resource="https://orders.example/mcp")
        cookie = headers["Set-Cookie"]
        check(
            cookie.startswith("__Host-oauth=") and cookie.endswith("; Secure"), "https: the cookie is bound to the host"
        )
        metadata = site.rows("/.well-known/oauth-authorization-server")
        check(metadata["client_id_metadata_document_supported"] is False, "without TLS, no client ID addresses")
        for address in ("https://127.0.0.1/client", "https://169.254.169.254/latest", f"http://127.0.0.1:{port}/open"):
            status, headers, text = site.authorize(address, resource="https://orders.example/mcp")
            check(status == 400 and "127" not in text, f"a client ID at {address}")


def check_login():
    hub = ThreadingHTTPServer(("127.0.0.1", 0), PlainOAuth)
    hub.daemon_threads = True
    threading.Thread(target=hub.serve_forever, daemon=True).start()
    api = f"http://127.0.0.1:{hub.server_port}"
    secret = CLIENT_SECRET.replace("'", "''")
    sql = f"""
CREATE TABLE members AS SELECT 583231 AS github_id, 'orders:read' AS scope;
CREATE AUTH session AS JWT (SECRET 'at-least-32-random-bytes-go-here', COOKIE 'sid');
CREATE LOGIN github AT '/login' (PROVIDER github, AUTHORIZE_URL '{api}/authorize', TOKEN_URL '{api}/token',
  USER_URL '{api}/user', EMAILS_URL '{api}/user/emails', CLIENT_ID 'orders', CLIENT_SECRET '{secret}',
  CALLBACK '$BASE/login/callback', SESSION session, ALLOW (SELECT scope FROM members WHERE github_id = $claims_sub));
CREATE AUTH assistants AS OAUTH SERVER (ISSUER '$BASE', USERS github);
CREATE ROUTE who GET '/who' REQUIRE assistants SCOPE 'orders:read' MCP TOOL 'Who am I'
  AS SELECT $claims_sub AS sub, $claims_username AS name, $claims_email AS email, $claims_login AS login;
CREATE ROUTE more GET '/more' REQUIRE assistants SCOPE 'orders:write' MCP TOOL 'More' AS SELECT 1 AS ok;
CREATE ROUTE leave POST '/leave' AS DELETE FROM members;
{OPEN}
"""
    with server(sql) as site:
        answers, visits, memory = asyncio.run(assistant(site, ["who"], "nobody"))
        expected = {"sub": "583231", "name": "octocat", "email": "mona@example.com", "login": "github"}
        check(json.loads(answers[0]) == [expected], f"signed in with GitHub ({answers})")
        check(memory.tokens.scope == "orders:read", "with the scope that ALLOW gives")

        client = site.client()
        browser = site.browser()
        _, _, text, fields = browser.page(client)
        check(
            "signed in as <strong>octocat</strong>" in text and "orders:write" not in text, "the page says who one is"
        )
        browser.cookies.pop("sid")
        status, answer, text = browser.post("/oauth/consent", {**fields, "answer": "allow"}, Origin=site.base)
        check(status == 200 and "Sign in first" in text, "consent needs the session, and does not go round for ever")
        _, _, _, fields = browser.page(client)
        landed = browser.post("/oauth/consent", {**fields, "answer": "allow"}, Origin=site.base)[1]["Location"]
        code = dict(parse_qsl(urlsplit(landed).query))["code"]
        tokens = site.exchange(client, code)[1]
        check(site.get("/who", tokens["access_token"])[0] == 200, "tokens of a login work")
        site.request("POST", "/leave")
        check(site.refresh(client, tokens["refresh_token"])[0] == 400, "ALLOW is asked again at each refresh")
        _, headers, _ = browser.authorize(client)
        status, _, text = browser.request("GET", headers["Location"])
        check(status == 403 and "may not use this server" in text, "and on the consent page")
        site.alive("a login")


class Documents(BaseHTTPRequestHandler):
    """Client ID metadata documents. /good is one; the others are not."""

    asked = []

    def do_GET(self):
        Documents.asked.append(self.path)
        me = f"http://{self.headers['Host']}{self.path}"
        document = {"client_id": me, "client_name": "Described", "redirect_uris": ["http://localhost/callback", HERE]}
        status, headers = 200, {"Content-Type": "application/json"}
        if self.path == "/moved":
            status, headers = 302, {"Location": "/good"}
        document.update(
            {
                "/liar": {"client_id": me + "x"},
                "/secret": {"client_secret": "x"},
                "/signed": {"token_endpoint_auth_method": "private_key_jwt"},
                "/large": {"client_name": "x" * 6000},
                "/nowhere": {"redirect_uris": []},
                "/implicit": {"grant_types": ["implicit"], "response_types": ["token"]},
                "/script": {"redirect_uris": ["javascript:alert(1)"]},
            }.get(self.path, {})
        )
        if self.path == "/text":
            headers = {"Content-Type": "text/plain"}
        if self.path == "/slow":
            time.sleep(8)
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, value)
        self.end_headers()
        try:
            self.wfile.write(json.dumps(document).encode())
        except ConnectionError:
            pass  # quackapi did not wait for /slow

    def log_message(self, *_):
        pass


def check_documents(site):
    documents = ThreadingHTTPServer(("127.0.0.1", 0), Documents)
    documents.daemon_threads = True
    threading.Thread(target=documents.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{documents.server_port}"
    status, _, text, _ = site.browser().page(base + "/good", redirect_uri="http://localhost:777/callback")
    check(
        status == 200 and "described at <strong>127.0.0.1</strong>" in text,
        f"a client that describes itself ({text[:300]})",
    )
    client, tokens = site.tokens(base + "/good")
    check(site.get("/orders", tokens["access_token"])[0] == 200, "gets tokens")
    check(site.refresh(client, tokens["refresh_token"])[0] == 200, "and keeps them fresh")
    check(Documents.asked.count("/good") == 1, "the description is read once")
    # Ten a minute from one network, so not all of these on one server.
    for path in ("/liar", "/secret", "/signed", "/large", "/nowhere", "/script", "/text", "/moved"):
        status, headers, text = site.browser().authorize(base + path)
        check(status == 400 and not headers["Location"] and "Too many" not in text, f"a description at {path}")
    for path in ("/", "/a/../good"):
        status, headers, _ = site.browser().authorize(base + path)
        check(status == 400 and not headers["Location"], f"a description at {path}")
    check("/" not in Documents.asked and "/a/../good" not in Documents.asked, "odd addresses are not even asked")
    check("Too many" not in site.browser().authorize(base + "/implicit")[2], "a tenth one is looked at")
    status, _, text = site.browser().authorize(base + "/good2")
    check(status == 400 and "Too many" in text, "one network cannot keep the lookups busy for all others")
    check("/good2" not in Documents.asked, "the eleventh is not asked for")
    check(site.browser().authorize(base + "/good")[0] == 303, "assistants that are known go on")


def check_slow_documents(site):
    documents = ThreadingHTTPServer(("127.0.0.1", 0), Documents)
    documents.daemon_threads = True
    threading.Thread(target=documents.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{documents.server_port}"
    status, _, text = site.browser().authorize(base + "/implicit")
    check(status == 400 and "the way this server does" in text, f"a client without the code flow ({text[-200:]})")
    started = time.monotonic()
    check(
        site.browser().authorize(base + "/slow")[0] == 400 and time.monotonic() - started < 7, "a slow one is given up"
    )
    for address in (
        "https://127.0.0.1/c",
        "https://10.0.0.1/c",
        "https://[::1]/c",
        "https://localhost/c",
        "https://u:p@a.example/c",
    ):
        check(site.browser().authorize(address)[0] == 400, f"a client ID at {address}")
    site.alive("client ID addresses")


def check_users_change(directory):
    print("== check_users_change")
    file, port = Path(directory) / "auth.sql", free_port()
    auth = f"CREATE AUTH assistants AS OAUTH SERVER (ISSUER 'http://127.0.0.1:{port}', USERS %s);"
    file.write_text(auth % "people")
    sql = f"""{TABLES}{OPEN}
CREATE AUTH people AS BASIC (SELECT hash FROM users WHERE name = $username);
CREATE AUTH staff AS BASIC (SELECT hash FROM users WHERE name = $username AND name <> 'ann');
CREATE ROUTE deploy POST '/deploy' AS SELECT count(*) AS n FROM quackapi_load('{file}');
FROM quackapi_load('{file}');
"""
    with server(sql, port) as site:
        client, _ = site.tokens()
        code = site.browser().allow(client)["code"]
        file.write_text(auth % "staff")
        check(site.post("/deploy", {})[0] == 200, "the file loads")
        status, body, _ = site.exchange(client, code)
        check(status == 400 and body["error"] == "invalid_grant", f"a code of the users before: {status} {body}")
        check("code" in site.browser().allow(client, "bob", "bob-pw"), "the new users sign in")
        site.alive("a change of USERS")


def main():
    global binary, extension
    binary, extension = sys.argv[1], str(Path(sys.argv[2]).resolve())
    # Each group starts a server of its own, so that the limits of one do not stop the next.
    for group in (
        check_official_client,
        check_metadata,
        check_codes,
        check_refresh,
        check_tokens,
        check_authorize,
        check_registration,
        check_consent,
        check_documents,
        check_slow_documents,
    ):
        print("==", group.__name__)
        with server(TABLES + ROUTES + OPEN, cors_origins="'https://inspector.example'") as site:
            group(site)
            check(not site.errors or all("INTERNAL" not in line for line in site.errors), "no internal errors")
    check_changes_under_way()
    check_limits()
    check_login()
    with tempfile.TemporaryDirectory() as directory:
        check_restart(directory)
        check_users_change(directory)
    if failures:
        sys.exit(f"{len(failures)} checks failed")
    print("oauth server checks passed")


if __name__ == "__main__":
    main()
