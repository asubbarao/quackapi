"""Check calls to an identity provider over https with DuckDB's httpfs: that they work, and that httpfs being lenient,
or the other side being hostile, changes nothing.

Usage: uv run --with cryptography python test/python/test_https_provider.py DUCKDB_BINARY QUACKAPI_EXTENSION
Installs httpfs from DuckDB's repository, or loads the file that QUACKAPI_HTTPFS names. Without either it checks
nothing, which is a failure under CI.
"""

import datetime
import json
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from http.server import ThreadingHTTPServer
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

from test_browser_login import APP, CLIENT_SECRET, PORT, Browser, PlainOAuth
from test_identity_provider import Key, check, failures, token

ISSUER, AUDIENCE = "https://provider.example", "app"
key = Key("k", "RS256")
sent = {}


def certificate(folder):
    private = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, "localhost")])
    now = datetime.datetime.now(datetime.timezone.utc)
    signed = (
        x509.CertificateBuilder()
        .subject_name(name)
        .issuer_name(name)
        .public_key(private.public_key())
        .serial_number(1)
        .not_valid_before(now - datetime.timedelta(days=1))
        .not_valid_after(now + datetime.timedelta(days=2))
        .add_extension(x509.SubjectAlternativeName([x509.DNSName("localhost")]), False)
        .add_extension(x509.BasicConstraints(ca=True, path_length=None), True)
        .sign(private, hashes.SHA256())
    )
    pem = serialization.Encoding.PEM
    (folder / "cert.pem").write_bytes(signed.public_bytes(pem))
    (folder / "key.pem").write_bytes(
        private.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    )


def answer(connection, context):
    try:
        with context.wrap_socket(connection, server_side=True) as client:
            path = client.recv(65536).split()[1].decode()
            sent[path] = 0

            def send(data):
                client.sendall(data)
                sent[path] += len(data)

            keys = json.dumps({"keys": [key.jwk()]}).encode()
            head = b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
            if path == "/endless":
                send(head + b"900000000\r\n\r\n")
                for _ in range(9000):
                    send(b" " * 100000)
            elif path == "/slow":
                send(head + b"1000\r\n\r\n")
                for _ in range(20):
                    send(b" ")
                    time.sleep(1)
            elif path == "/moved":
                send(b"HTTP/1.1 302 Found\r\nLocation: /keys\r\nContent-Length: 0\r\n\r\n")
            else:
                send(head + str(len(keys)).encode() + b"\r\n\r\n" + keys)
    except OSError:
        pass  # quackapi did not trust the certificate, or did not wait for the rest


class Hub(PlainOAuth):
    def answer(self, status, body, **headers):
        # Python ends TLS without saying so, which curl takes for a cut answer when it does not know the length.
        super().answer(status, body, **{"Content-Length": str(len(json.dumps(body).encode())), **headers})


def check_login(binary, load, extension, context):
    """The whole way with a provider like GitHub: the token, the user and the addresses come over https."""
    plain, tls = (ThreadingHTTPServer(("127.0.0.1", 0), Hub) for _ in range(2))
    tls.socket = context.wrap_socket(tls.socket, server_side=True)
    for hub in (plain, tls):
        threading.Thread(target=hub.serve_forever, daemon=True).start()
    api = f"https://localhost:{tls.server_port}"
    sql = f"""{load} LOAD '{extension}';
CREATE AUTH session AS JWT (SECRET 'at-least-32-random-bytes-go-here', COOKIE 'sid');
CREATE LOGIN github AT '/login' (PROVIDER github, AUTHORIZE_URL 'http://127.0.0.1:{plain.server_port}/authorize',
  TOKEN_URL '{api}/token', USER_URL '{api}/user', EMAILS_URL '{api}/user/emails', CLIENT_ID 'orders',
  CLIENT_SECRET '{CLIENT_SECRET.replace("'", "''")}', CALLBACK '{APP}/callback', SESSION session);
CREATE ROUTE who GET '/who' REQUIRE session AS SELECT $claims_sub AS sub, $claims_email AS email;
FROM quackapi_serve({PORT}, access_log := false, http_client := 'httplib', block := true);"""
    server = subprocess.Popen([binary, "-unsigned", "-bail", "-c", sql], stdout=subprocess.DEVNULL)
    try:
        for _ in range(100):
            try:
                Browser().get("/healthz")
                break
            except OSError:
                time.sleep(0.1)
        browser = Browser()
        status, _, body = browser.sign_in("/login")
        user = browser.get("/who")[2]
        check(status == 302 and "583231" in user and "mona@example.com" in user, f"GitHub over https ({body} {user})")
    finally:
        server.kill()
        server.wait()


def main():
    binary, extension = sys.argv[1], str(Path(sys.argv[2]).resolve())
    httpfs = os.environ.get("QUACKAPI_HTTPFS")
    load = f"LOAD '{httpfs}';" if httpfs else "INSTALL httpfs; LOAD httpfs;"
    probe = subprocess.run([binary, "-unsigned", "-bail", "-c", load], capture_output=True, text=True)
    if probe.returncode:
        print("httpfs is not available, so nothing was checked: " + probe.stderr.strip()[:300])
        sys.exit(1 if os.environ.get("CI") else 0)

    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        certificate(folder)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(folder / "cert.pem", folder / "key.pem")
        listener = socket.create_server(("127.0.0.1", 0))

        def serve():
            while True:
                connection, _ = listener.accept()
                threading.Thread(target=answer, args=(connection, context), daemon=True).start()

        threading.Thread(target=serve, daemon=True).start()
        base = f"https://localhost:{listener.getsockname()[1]}"
        signed = token(key, {"iss": ISSUER, "aud": AUDIENCE, "sub": "ann", "exp": int(time.time()) + 600})

        def verify(path, settings=""):
            """Whether a token is accepted with the keys at `path`, why not, and how long that took."""
            started = time.monotonic()
            sql = f"""{load} LOAD '{extension}'; {settings}
CREATE AUTH provider AS JWT (JWKS '{base}{path}', ALGORITHM RS256, ISSUER '{ISSUER}', AUDIENCE '{AUDIENCE}');
SELECT quackapi_verify_auth('provider', '{signed}') AS answer;"""
            run = subprocess.run([binary, "-unsigned", "-bail", "-json", "-c", sql], capture_output=True, text=True)
            assert run.returncode == 0, run.stderr
            result = json.loads(run.stdout[run.stdout.rindex('[{"answer"') :])[0]["answer"]
            result = json.loads(result) if isinstance(result, str) else result
            return result["ok"], result["reason"], time.monotonic() - started

        trust = f"SET GLOBAL ca_cert_file = '{folder / 'cert.pem'}';"
        lenient = "SET GLOBAL enable_server_cert_verification = false;"
        for client in ("curl", "httplib"):
            use = f"SET GLOBAL httpfs_client_implementation = '{client}';"
            ok, reason, _ = verify("/keys", use + trust)
            check(ok, f"{client}: the keys are read over https ({reason})")
            ok, reason, _ = verify("/keys", use + lenient)
            check(not ok and "not available" in reason, f"{client}: an unknown certificate is refused ({reason})")
            ok, reason, _ = verify("/moved", use + trust)
            check(not ok and "302" in reason, f"{client}: a redirect is not followed ({reason})")
            ok, reason, _ = verify("/endless", use + trust)
            check(
                not ok and sent.get("/endless", 0) < 100_000_000, f"{client}: an endless answer ends ({sent}, {reason})"
            )
            ok, reason, took = verify("/slow", use + trust)
            check(not ok and 4 < took < 12, f"{client}: a slow answer is given up ({took:.1f} s, {reason})")
        check_login(binary, load + trust, extension, context)
    if failures:
        sys.exit(f"{len(failures)} checks failed")
    print("https provider checks passed")


if __name__ == "__main__":
    main()
