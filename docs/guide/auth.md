# Auth — API keys, JWT, and REQUIRE

Protect a route with three steps:

1. **`CREATE AUTH`** — register a scheme  
2. **Issue credentials** — API keys via `quackapi_add_api_key`, or mint a JWT with your secret  
3. **`REQUIRE <scheme>`** on the route (or inherit from a [GROUP](groups.md))

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## API key

```sql
CREATE AUTH site AS API_KEY;
-- default header: X-API-Key

SELECT * FROM quackapi_add_api_key('site', 'k-secret', 'alice');
-- stores SHA-256 of the key only; returns subject 'alice'

CREATE ROUTE secure GET '/secure' REQUIRE site AS
SELECT true AS ok, 'alice' AS sub;
```

```sh
curl http://127.0.0.1:8000/secure -H 'X-API-Key: k-secret'
# [{"ok":true,"sub":"alice"}]
# HTTP 200

curl http://127.0.0.1:8000/secure
# {"detail":"Not authenticated"}
# HTTP 401
# WWW-Authenticate: ApiKey

curl http://127.0.0.1:8000/secure -H 'X-API-Key: wrong'
# HTTP 401
```

### Custom header name

```sql
CREATE AUTH custom AS API_KEY ( HEADER 'X-Custom-Key' );
```

Inspect schemes (secrets never appear):

```sql
SELECT name, kind, header FROM quackapi_auths();
-- site | API_KEY | X-API-Key
```

---

## JWT (HS256)

```sql
CREATE AUTH jwt_auth AS JWT ( SECRET 'conformance-secret' );
-- optional: ALGORITHM HS256  (only HS256 is accepted)

CREATE ROUTE jwt_route GET '/jwt' REQUIRE jwt_auth AS
SELECT $claims_sub AS sub, $claims_role AS role;
```

Clients send `Authorization: Bearer <token>`. Verified claims bind as `$claims_*`
(missing claim → SQL `NULL`).

```sh
# Missing / bad token → 401
curl http://127.0.0.1:8000/jwt
# HTTP 401

# Valid HS256 JWT with secret conformance-secret → 200
curl http://127.0.0.1:8000/jwt -H "Authorization: Bearer $JWT"
# [{"status":"ok"}]
```

Mint a test token (Python):

```python
import base64, hashlib, hmac, json, time

def b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()

secret = b"conformance-secret"
header = b64url(json.dumps({"alg": "HS256", "typ": "JWT"}, separators=(",", ":")).encode())
payload = b64url(json.dumps({"sub": "alice", "exp": int(time.time()) + 3600}, separators=(",", ":")).encode())
sig = b64url(hmac.new(secret, f"{header}.{payload}".encode(), hashlib.sha256).digest())
print(f"{header}.{payload}.{sig}")
```

Use a random secret of at least 32 bytes: anyone who guesses it can sign tokens. To sign tokens in SQL instead,
see [Your own sessions](#your-own-sessions).

`ISSUER '<iss>'` and `AUDIENCE '<aud>'` are optional here. When given, a token must carry them.

---

## Tokens from an identity provider

Auth0, Okta, Google, Amazon Cognito and others sign tokens with a private key and publish the public one at a JWKS
address. Name that address and quackapi fetches the keys and checks each token itself:

```sql
CREATE AUTH login AS JWT (
  JWKS 'https://your-tenant.auth0.com/.well-known/jwks.json',
  ALGORITHM RS256,
  ISSUER 'https://your-tenant.auth0.com/',
  AUDIENCE 'https://orders.example'
);

CREATE ROUTE me GET '/me' REQUIRE login AS SELECT $claims_sub AS user;
```

| Provider | `ISSUER` | `JWKS` | `AUDIENCE` |
|---|---|---|---|
| Auth0 | `https://<tenant>.auth0.com/` (with the final slash) | `https://<tenant>.auth0.com/.well-known/jwks.json` | your API's identifier |
| Okta | `https://<org>.okta.com/oauth2/default` | `<issuer>/v1/keys` | the authorization server's audience |
| Google ID tokens | `https://accounts.google.com` | `https://www.googleapis.com/oauth2/v3/certs` | your client ID |
| Amazon Cognito | `https://cognito-idp.<region>.amazonaws.com/<pool>` | `<issuer>/.well-known/jwks.json` | your app client ID; access tokens also need `AUDIENCE_CLAIM 'client_id'` |

For any other provider, `<issuer>/.well-known/openid-configuration` lists the exact `issuer` and `jwks_uri`.

What is checked, all of it on every request except the signature of a token already seen:

- The signature, with the key the token names (`kid`), and only with the scheme's `ALGORITHM`: `RS256` or `ES256`.
  A token cannot choose its algorithm, and keys or key addresses inside a token are ignored.
- `iss` equals `ISSUER`, and `aud` is or contains `AUDIENCE`. Both are required, because a provider's keys also sign
  tokens for other applications.
- `exp` is present and in the future, and `nbf` has passed. `LEEWAY <seconds>` (0 to 300, default 0) allows for clocks
  that differ.

How keys are fetched:

- Only from the address in `CREATE AUTH`, which must be `https://` (`http://` works for localhost, for tests). The
  certificate is always checked, whatever httpfs is set to, and redirects are not followed.
- `https://` needs an HTTP client with TLS. `quackapi_serve` loads `curl_httpfs` when it can; otherwise `LOAD httpfs`.
- On the first token, then every `REFRESH <seconds>` (default 600). A token with an unknown `kid` causes one extra
  fetch, at most every 10 seconds, so a new key works at once and made-up ones cannot flood the provider.
- If the address stops answering, fetched keys stay in use for six refresh periods. After that, or when no key was
  ever fetched, every request gets **503** until it answers again. Nobody is let in unchecked.

A refused client sees only `Invalid authentication credentials`. To see why, ask from SQL:

```sql
SELECT (quackapi_verify_auth('login', '<token>')).reason;
-- the audience (aud) does not include https://orders.example

SELECT name, keys_loaded, keys_error FROM quackapi_auths();
```

---

## Your own sessions

`quackapi_sign_token(scheme, claims, expires_in_seconds)` signs a token with a scheme's secret, so a login route
never has to spell the secret out. With `COOKIE '<name>'` the scheme also reads its token from a cookie, which is how
a browser signs in to pages, [event streams and WebSockets](stream.md): those cannot send an `Authorization` header.

This route takes a token from the identity provider above and starts a one-hour session:

```sql
CREATE AUTH session AS JWT ( SECRET 'at-least-32-random-bytes-go-here', COOKIE '__Host-session' );

CREATE ROUTE sign_in POST '/session' REQUIRE login AS
SELECT true AS ok,
       '__Host-session=' || quackapi_sign_token('session', {'sub': $claims_sub}::JSON, 3600)
       || '; Path=/; Secure; HttpOnly; SameSite=Lax' AS set_cookie;

CREATE ROUTE my_orders GET '/orders' REQUIRE session AS
SELECT $claims_sub AS user;
```

- `claims` is a JSON object. The function adds `iat` and `exp`, and the scheme's `ISSUER` and `AUDIENCE`.
- A signed token cannot be taken back before it expires, so keep the time short.
- A bearer token in the request wins over the cookie, and a wrong one is not rescued by it.
- Browsers send cookies with requests that other sites' pages make. So with a cookie, every method except GET, HEAD
  and OPTIONS, and every WebSocket, also needs an `Origin` header that is this server or is listed by name in
  `cors_origins` (`*` does not count). Otherwise the answer is **403**. Do not change data in a GET route.
- Behind a proxy, pass the original `Host` on, or list the public address in `cors_origins`.
- Anyone who can run SQL in this database can sign tokens. Do not offer a route that runs a client's SQL next to it.

---

## Claims in handlers

Verified JWT (and API-key) claims bind as **`$claims_<name>`**.

| Claim key in token | SQL parameter |
|--------------------|---------------|
| `sub` | `$claims_sub` |
| `tenant` | `$claims_tenant` |
| `role` | `$claims_role` |
| any other key | `$claims_<key>` |

Missing claim → SQL `NULL` (not 422). Example:

```sql
CREATE ROUTE me GET '/me' REQUIRE site AS
SELECT $claims_sub AS user;
```

Claims power [row access & masking policies](policies.md).

---

## REQUIRE placement

```sql
CREATE ROUTE me2 GET '/me2' STATUS 201 REQUIRE site AS
SELECT $claims_sub AS user;
```

`STATUS` and `REQUIRE` may appear in either order before `AS`.

A non-existent scheme name is allowed at `CREATE` time (fail closed at request with auth error). Prefer creating the auth first.

Group-level default auth: [CREATE GROUP](groups.md). Route-level `REQUIRE` wins over the group.

---

## Replace and drop

```sql
CREATE OR REPLACE AUTH site AS API_KEY ( HEADER 'X-Site-Key' );
DROP AUTH site;
```

```sql
SELECT * FROM quackapi_add_api_key('site', 'raw-key', 'alice');
-- error if scheme missing or not API_KEY
```

---

## Verify from SQL (optional)

```sql
SELECT (quackapi_verify_auth('site', 'k-secret')).ok;      -- true
SELECT (quackapi_verify_auth('site', 'k-secret')).status;  -- 200
SELECT (quackapi_verify_auth('site', 'wrong')).ok;         -- false
SELECT (quackapi_verify_auth('jwt_auth', 'x')).reason;     -- the token is not header.payload.signature
```

---

## Next

- [CREATE GROUP](groups.md) — shared auth on a prefix  
- [Policies](policies.md) — claims-keyed row filters and masks
