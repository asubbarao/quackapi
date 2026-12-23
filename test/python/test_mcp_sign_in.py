"""Check that an AI assistant can sign its user in: the official MCP client runs its own OAuth login against /mcp.

The provider is a stand-in on this machine that registers clients, insists on PKCE, and signs a token for
the address the client names, as MCP asks of providers.

Usage: uv run --with cryptography --with mcp==2.4.1 python test/python/test_mcp_sign_in.py
           DUCKDB_BINARY QUACKAPI_EXTENSION
"""

import asyncio
import hashlib
import http.client
import json
import secrets
import socket
import subprocess
import sys
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qsl, urlencode, urlsplit

import httpx2
from mcp import Client
from mcp.client.auth import AuthorizationCodeResult, OAuthClientProvider
from mcp.client.streamable_http import streamable_http_client
from mcp.shared.auth import OAuthClientMetadata

from test_identity_provider import Key, b64, check, failures, token

CALLBACK = "http://127.0.0.1:1/callback"
WELL_KNOWN = "/.well-known/oauth-protected-resource"
key, stranger = Key("k-1", "RS256"), Key("k-1", "RS256")


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class StandIn(BaseHTTPRequestHandler):
    issuer = ""
    clients, codes = set(), {}
    logins = []  # the query of every visit to the login page

    def answer(self, status, body, **headers):
        self.send_response(status)
        for name, value in {"Content-Type": "application/json", **headers}.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(json.dumps(body).encode())

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path == "/.well-known/oauth-authorization-server":
            return self.answer(
                200,
                {
                    "issuer": self.issuer,
                    "authorization_endpoint": f"{self.issuer}/authorize",
                    "token_endpoint": f"{self.issuer}/token",
                    "registration_endpoint": f"{self.issuer}/register",
                    "response_types_supported": ["code"],
                    "code_challenge_methods_supported": ["S256"],
                    "token_endpoint_auth_methods_supported": ["none"],
                },
            )
        if url.path == "/keys":
            return self.answer(200, {"keys": [key.jwk()]})
        if url.path == "/authorize":
            query = dict(parse_qsl(url.query))
            if query["client_id"] not in self.clients or query["code_challenge_method"] != "S256":
                return self.answer(400, {"error": "invalid_request"})
            self.logins.append(query)
            code = secrets.token_urlsafe(8)
            self.codes[code] = query
            back = urlencode({"code": code, "state": query["state"]})
            return self.answer(302, {}, Location=f"{query['redirect_uri']}?{back}")
        return self.answer(404, {})

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"])).decode()
        if self.path == "/register":
            client = f"client-{len(self.clients)}"
            self.clients.add(client)
            return self.answer(201, {**json.loads(body), "client_id": client})
        form = dict(parse_qsl(body))
        grant = self.codes.pop(form.get("code"), None)
        challenge = b64(hashlib.sha256(form.get("code_verifier", "").encode()).digest())
        if not grant or grant["code_challenge"] != challenge or grant["resource"] != form.get("resource"):
            return self.answer(400, {"error": "invalid_grant"})
        access = sign(aud=form["resource"], scope=grant.get("scope", ""))
        return self.answer(200, {"access_token": access, "token_type": "Bearer", "expires_in": 600})

    def log_message(self, *_):
        pass


def sign(with_key=key, **changes):
    claims = {"iss": StandIn.issuer, "sub": "alice", "exp": int(time.time()) + 600, **changes}
    return token(with_key, json.dumps(claims))


@contextmanager
def server(binary, extension, public_tool, audience=None):
    port = free_port()
    address = f"http://127.0.0.1:{port}/mcp"
    public = "CREATE ROUTE catalog GET '/catalog' MCP TOOL 'Products' AS SELECT 'anvil' AS product;"
    sql = f"""
LOAD '{extension}';
CREATE AUTH login AS JWT (JWKS '{StandIn.issuer}/keys', ALGORITHM RS256, ISSUER '{StandIn.issuer}',
                          AUDIENCE '{audience or address}', SCOPE 'orders:read profile');
CREATE AUTH keys AS API_KEY;
CREATE TABLE orders AS SELECT * FROM (VALUES (1, 'alice'), (2, 'bob')) t(id, customer);
CREATE ROW ACCESS POLICY own AS (customer VARCHAR) RETURNS BOOLEAN USING (customer = $claims_sub);
ALTER TABLE orders ADD ROW ACCESS POLICY own ON (customer);
CREATE ROUTE my_orders GET '/orders' REQUIRE LOGIN MCP TOOL 'Your orders' AS SELECT * FROM orders;
{public if public_tool else ''}
SELECT * FROM quackapi_serve({port}, access_log := false, http_client := 'httplib', block := true);
"""
    process = subprocess.Popen([binary, "-unsigned", "-c", sql], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    threading.Thread(target=lambda: [None for _ in process.stderr], daemon=True).start()
    try:
        deadline = time.monotonic() + 20
        while True:
            try:
                request(port, "/healthz")
                break
            except OSError:
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("the server did not start")
                time.sleep(0.05)
        yield port, address
    finally:
        process.kill()
        process.wait()


def request(port, path, method="GET", body=None, **headers):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
    try:
        connection.request(method, path, body, {name.replace("_", "-"): value for name, value in headers.items()})
        response = connection.getresponse()
        text = response.read().decode()
        return response.status, response.headers, json.loads(text) if text else None
    finally:
        connection.close()


def rpc(port, method, name=None, **headers):
    params = {"name": name, "arguments": {}} if name else {}
    body = json.dumps({"jsonrpc": "2.0", "id": 7, "method": method, "params": params})
    return request(port, "/mcp", "POST", body, Content_Type="application/json", **headers)


class Memory:
    tokens = client = None

    async def get_tokens(self):
        return self.tokens

    async def set_tokens(self, tokens):
        self.tokens = tokens

    async def get_client_info(self):
        return self.client

    async def set_client_info(self, client):
        self.client = client


@contextmanager
def assistant(address, mode):
    """The official client, with a browser that signs in and agrees at once."""
    landed = {}

    async def visit(url):
        async with httpx2.AsyncClient(trust_env=False) as browser:
            answer = await browser.get(url)
        landed.update(parse_qsl(urlsplit(answer.headers["location"]).query))

    async def callback():
        return AuthorizationCodeResult(code=landed["code"], state=landed["state"])

    login = OAuthClientProvider(
        server_url=address,
        client_metadata=OAuthClientMetadata(
            client_name="test", redirect_uris=[CALLBACK], token_endpoint_auth_method="none"
        ),
        storage=Memory(),
        redirect_handler=visit,
        callback_handler=callback,
    )
    http_client = httpx2.AsyncClient(auth=login, trust_env=False)
    yield Client(streamable_http_client(address, http_client=http_client), mode=mode)


async def talk(address, mode, tools):
    """Connect, list and call. Returns the answers, and how many logins had happened after connecting."""
    with assistant(address, mode) as client:
        async with client:
            listed = sorted(tool.name for tool in (await client.list_tools()).tools)
            logins = len(StandIn.logins)
            answers = [(await client.call_tool(tool, {})).content[0].text for tool in tools]
            return listed, logins, answers


def check_every_tool_needs_login(binary, extension):
    with server(binary, extension, public_tool=False) as (port, address):
        base = address[: -len("/mcp")]
        status, headers, body = rpc(port, "tools/list")
        check(
            status == 401
            and headers["WWW-Authenticate"]
            == f'Bearer resource_metadata="{base}{WELL_KNOWN}/mcp", scope="orders:read profile"',
            "with only protected tools, connecting is refused with the way to sign in",
        )
        expected = {
            "resource": address,
            "authorization_servers": [StandIn.issuer],
            "scopes_supported": ["orders:read", "profile"],
            "bearer_methods_supported": ["header"],
        }
        for path in (WELL_KNOWN, WELL_KNOWN + "/mcp"):
            status, headers, body = request(port, path)
            check(status == 200 and body == expected and headers["Cache-Control"] == "no-store", f"metadata at {path}")
        check(request(port, WELL_KNOWN + "/other")[0] == 404, "no metadata for other paths")
        check(request(port, WELL_KNOWN, "POST", "{}")[0] in (404, 405), "metadata is read-only")

        for what, bad in {
            "signed by someone else": sign(stranger, aud=address),
            "for another server": sign(aud="https://elsewhere.example/mcp"),
            "expired": sign(aud=address, exp=int(time.time()) - 5),
        }.items():
            status, headers, _ = rpc(port, "tools/call", "my_orders", Authorization=f"Bearer {bad}")
            check(status == 401 and 'error="invalid_token"' in headers["WWW-Authenticate"], f"a token {what}")

        for mode in ("auto", "legacy"):
            StandIn.logins.clear()
            listed, logins, answers = asyncio.run(talk(address, mode, ["my_orders", "my_orders"]))
            check(listed == ["my_orders"] and logins == 1, f"{mode}: the client signs in when it connects")
            check(json.loads(answers[0]) == [{"id": 1, "customer": "alice"}], f"{mode}: and sees only alice's orders")
            check(len(StandIn.logins) == 1, f"{mode}: one login is enough")
            check(
                StandIn.logins[0]["resource"] == address and StandIn.logins[0]["scope"] == "orders:read profile",
                f"{mode}: it asked for this server and these scopes",
            )


def check_some_tools_need_login(binary, extension):
    with server(binary, extension, public_tool=True) as (port, address):
        check(rpc(port, "tools/list")[0] == 200, "with a public tool, anyone can connect")
        check(rpc(port, "tools/call", "catalog")[0] == 200, "and call the public tool")
        status, headers, body = rpc(port, "tools/call", "my_orders")
        check(
            status == 401 and body["id"] == 7 and "resource_metadata=" in headers["WWW-Authenticate"],
            "a protected tool asks for a sign-in",
        )
        StandIn.logins.clear()
        listed, logins, answers = asyncio.run(talk(address, "auto", ["catalog", "my_orders"]))
        check(listed == ["catalog", "my_orders"] and logins == 0, "the client connects without a login")
        check(len(StandIn.logins) == 1 and '"alice"' in answers[1], "and signs in at the protected tool")


def check_address(binary, extension):
    with server(binary, extension, public_tool=False, audience="orders-api") as (port, _):
        for host, expected in {
            "orders.example": "https://orders.example/mcp",
            "orders.example:8443": "https://orders.example:8443/mcp",
            "localhost:9000": "http://localhost:9000/mcp",
            "[::1]:9000": "http://[::1]:9000/mcp",
            "127.evil.example": "https://127.evil.example/mcp",
            'x" , realm="y': f"http://127.0.0.1:{port}/mcp",
        }.items():
            _, headers, _ = rpc(port, "tools/list", Host=host)
            _, _, body = request(port, WELL_KNOWN, Host=host)
            metadata = expected[: -len("/mcp")] + WELL_KNOWN + "/mcp"
            check(
                body["resource"] == expected and f'resource_metadata="{metadata}"' in headers["WWW-Authenticate"],
                f"the address for Host {host}",
            )
    public = "https://orders.example/api/mcp"
    with server(binary, extension, public_tool=False, audience=public) as (port, _):
        _, headers, _ = rpc(port, "tools/list")
        check(
            request(port, WELL_KNOWN)[2]["resource"] == public
            and f'"https://orders.example/api{WELL_KNOWN}/mcp"' in headers["WWW-Authenticate"],
            "an AUDIENCE that is the public address wins over Host",
        )


def main():
    binary, extension = sys.argv[1], str(Path(sys.argv[2]).resolve())
    provider = ThreadingHTTPServer(("127.0.0.1", 0), StandIn)
    StandIn.issuer = f"http://127.0.0.1:{provider.server_address[1]}"
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    check_every_tool_needs_login(binary, extension)
    check_some_tools_need_login(binary, extension)
    check_address(binary, extension)
    if failures:
        sys.exit(f"{len(failures)} checks failed")
    print("ok")


if __name__ == "__main__":
    main()
