# Auth — API keys, JWT, and REQUIRE

Protect a route with three steps:

1. **`CREATE AUTH`** — register a scheme  
2. **Issue credentials** — [API keys](api-keys.md) via `quackapi_create_api_key`, or mint a JWT with your secret  
3. **`REQUIRE <scheme>`** on the route (or inherit from a [GROUP](groups.md))

To check the signature on webhooks from Stripe, GitHub, Slack and others, see [webhooks](webhooks.md#receiving).

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## API key

```sql
CREATE AUTH site AS API_KEY;
-- default header: X-API-Key

SELECT * FROM quackapi_add_api_key('site', 'k-secret', 'alice');
-- stores SHA-256 of the key only; returns subject 'alice'
-- 'k-secret' is for trying it out. For a real client: FROM quackapi_create_api_key('site', 'alice');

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

[API keys](api-keys.md) has the rest: keys that expire, scopes, quotas, rotating, revoking, and usage per key.

### In the address or a cookie

```sql
CREATE AUTH feed AS API_KEY ( QUERY 'key', COOKIE 'feed_key' );
```

The key is then read from `?key=…` or that cookie, and from no other header than `Authorization: Bearer`. Name `HEADER` as
well to accept that too. Addresses end up in histories and in the logs of proxies, so use `QUERY` only for clients that
cannot send a header, such as feed readers. quackapi's own log leaves the key out.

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

## User name and password (HTTP Basic)

The browser asks for a name and password in its own window, and tools such as `curl -u` send them. The scheme is a
query that finds the user's hash:

```sql
CREATE TABLE staff (name VARCHAR PRIMARY KEY, password VARCHAR, role VARCHAR);
INSERT INTO staff VALUES ('ada', quackapi_hash_password('love:lace'), 'admin');

CREATE AUTH staff AS BASIC (SELECT password, role FROM staff WHERE name = $username);

CREATE ROUTE reports GET '/reports' REQUIRE staff AS SELECT $claims_sub AS name, $claims_role AS role;
```

```sh
curl -u ada:love:lace http://127.0.0.1:8000/reports
# [{"name":"ada","role":"admin"}]
```

- The first column is a hash from [`quackapi_hash_password`](#passwords) or Django. Every other column is a claim.
- Checking a hash is slow on purpose, so an accepted password is remembered, in memory and not in readable form, until
  the hash in the table changes. Deleting a user or changing the hash takes effect on the next request.
- An unknown name takes as long to refuse as a wrong password.
- Put a [`RATE LIMIT`](../reference/ddl.md) on the route. Counted by address, the default, it refuses further guesses
  before the password is checked.
- The password travels with every request, so use [HTTPS](https.md).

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
# [{"sub":"alice","role":null}]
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

Use a random secret of at least 32 bytes, such as the output of `openssl rand -hex 32`: anyone who guesses it can sign
tokens. To sign tokens in SQL instead,
see [Your own sessions](#your-own-sessions).

### Keep the secret out of your SQL

The file with your routes ends up in git, so take the secret from an environment variable:

```sql
CREATE AUTH staff AS JWT ( SECRET getenv('JWT_SECRET') );
```

```sh
JWT_SECRET=$(cat /run/secrets/jwt) duckdb app.db -f app.sql
```

- It works for every secret in a statement: `SECRET` and `PREVIOUS_SECRET` here and in [webhooks](webhooks.md), and the
  `CLIENT_SECRET` of a [login](#signing-in-from-a-browser).
- A variable that is not set, or is empty, is an error that names it.
- [`quackapi_save()`](after-a-restart.md#secrets) keeps the variable's name, never its value, and reads the variable again
  at the next start. To change the secret, change the variable and restart.
- `SET enable_external_access = false` forbids it, as it does DuckDB's own `getenv()`, so create or restore first.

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

## Signing in from a browser

`CREATE LOGIN` adds the two routes a web page needs to sign people in with a provider. It uses OpenID Connect's
authorization code flow with PKCE, and ends with a session cookie of your own:

```sql
CREATE AUTH session AS JWT ( SECRET getenv('SESSION_SECRET'), COOKIE '__Host-session' );

CREATE LOGIN google AT '/login' (
  ISSUER 'https://accounts.google.com',
  CLIENT_ID '<client id>', CLIENT_SECRET getenv('GOOGLE_CLIENT_SECRET'),
  CALLBACK 'https://orders.example/login/callback',
  SESSION session
);

CREATE ROUTE me GET '/me' REQUIRE session AS
SELECT $claims_sub AS id, $claims_email AS email, $claims_name AS name;
```

1. At the provider, register an application with `CALLBACK` as its redirect address, character for character.
2. Link to `/login`. Add `?return_to=/orders` to come back to a page; only paths on this server are followed.
3. Use `REQUIRE session` on routes, streams and WebSockets.
4. Say [who may enter](#who-may-enter). Without that, everyone with an account at the provider can sign in.

`ISSUER` is the value from the table above. The provider's other addresses and keys come from its discovery document,
`<issuer>/.well-known/openid-configuration`, under the same rules as `JWKS`.

| Option | Meaning |
|---|---|
| `CLIENT_SECRET` | Leave out for a public client |
| `SCOPE` | Default `openid email profile` |
| `CLAIMS` | Claims copied from the ID token to the session, default `email, email_verified, name`. `'groups AS teams'` copies one under another name |
| `ALLOW` | A query that says [who may enter](#who-may-enter) |
| `EXPIRES` | Length of the session in seconds, default 3600 |
| `RETURN_TO` | Where to go without `return_to`, default `/` |
| `ALGORITHM` | `RS256` (default) or `ES256`, for the ID token |

- The session holds `sub`, the copied claims, and `login`, the name of the `CREATE LOGIN`. With more than one
  provider, a user is `login` and `sub` together.
- `sub` is the user's ID. Trust `email` only when `email_verified` is `true`.
- Only the browser that started a login can finish it, within 10 minutes. Open the site at the host that `CALLBACK`
  names, or the cookie is not there on the way back.
- A failed login answers 401, 403 for a user that `ALLOW` does not name, and 503 when the provider cannot be reached. The reason is in
  `SELECT name, last_error FROM quackapi_logins()` and on stderr.
- `DROP LOGIN <name>` removes both routes. People who are signed in stay so until their session expires.

To sign out, clear the cookie. `REQUIRE session` on the route keeps other sites from doing it:

```sql
CREATE ROUTE sign_out POST '/logout' REQUIRE session AS
SELECT '__Host-session=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Lax' AS set_cookie;
```

### Who may enter

`ALLOW` is a query that runs at each sign-in. It gets what the session would hold as `$claims_<name>`. A user for whom
it returns a row may enter, and its columns become claims too. Everyone else gets **403**:

```sql
CREATE TABLE members (github_id BIGINT PRIMARY KEY, role VARCHAR);
INSERT INTO members VALUES (583231, 'admin');

CREATE LOGIN github AT '/login/github' (
  PROVIDER github,
  CLIENT_ID '<client id>', CLIENT_SECRET getenv('GITHUB_CLIENT_SECRET'),
  CALLBACK 'https://orders.example/login/github/callback',
  SESSION session,
  ALLOW ( SELECT role FROM members WHERE github_id = $claims_sub )
);

CREATE ROUTE team GET '/team' REQUIRE session AS
SELECT $claims_username AS name, $claims_role AS role;
```

- Compare `$claims_sub`, or `$claims_email` where `$claims_email_verified = 'true'`. A user name or a display name can
  be changed, and someone else can then take it.
- Every value is text, and `NULL` when the provider did not send it.
- A column with the name of a copied claim replaces it, whatever the case of the letters. `NULL` removes it.
- A query that fails, or that returns two rows, lets nobody in.
- Someone who loses their row keeps a session that has already started until it expires. Lower `EXPIRES` to shorten
  that.

### GitHub

GitHub signs people in with OAuth 2.0 but without OpenID Connect, so there is no `ISSUER`. `PROVIDER github`, as above,
knows its addresses. Register an [OAuth app](https://github.com/settings/developers) with `CALLBACK` as its
authorization callback URL.

- `sub` is the number of the account, which never changes. `username` is the name on GitHub, which can.
- `email` is the primary address, and only there if GitHub has verified it. `email_verified` is then `true`.
- The scopes are `read:user user:email`, which only read. The access token is used for these two questions and then
  dropped: it is not in the session, a log or an error.
- For GitHub Enterprise Server, add `AUTHORIZE_URL`, `TOKEN_URL`, `USER_URL` and `EMAILS_URL` with your own addresses.

### Other providers without OpenID Connect

Describe them yourself. quackapi swaps the code for an access token and asks `USER_URL` who it belongs to:

```sql
CREATE LOGIN chat AT '/login/chat' (
  AUTHORIZE_URL 'https://chat.example/oauth2/authorize',
  TOKEN_URL 'https://chat.example/api/oauth2/token',
  USER_URL 'https://chat.example/api/users/me',
  SUBJECT 'id', CLAIMS 'username, profile.locale AS locale', SCOPE 'identify',
  CLIENT_ID '<client id>', CLIENT_SECRET getenv('CHAT_CLIENT_SECRET'),
  CALLBACK 'https://orders.example/login/chat/callback',
  SESSION session
);
```

- `SUBJECT` names the member of the answer that becomes `sub`. Take an ID that never changes and is never given to
  another user, not a name or an address.
- In `SUBJECT` and `CLAIMS`, `profile.locale` is the member `locale` of the object `profile`.
- `SECRET_IN body` sends the client secret in the form instead of an `Authorization` header.
- `EMAILS_URL` is for lists in GitHub's form: `email`, `primary` and `verified`.
- Prefer `ISSUER` when the provider has both: an ID token is signed, and made for your application only.

---

## Your own sessions

`quackapi_sign_token(scheme, claims, expires_in_seconds)` signs a token with a scheme's secret, so a login route
never has to spell the secret out. With `COOKIE '<name>'` the scheme also reads its token from a cookie, which is how
a browser signs in to pages, [event streams and WebSockets](stream.md): those cannot send an `Authorization` header.

`CREATE LOGIN` does this for browsers. An app that already has a provider's token can swap it for a session:

```sql
CREATE AUTH session AS JWT ( SECRET getenv('SESSION_SECRET'), COOKIE '__Host-session' );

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

## One database per tenant

When each customer's data must stay apart, give each customer a database file, and let the token pick it. With
`TENANT_CLAIM '<claim>'` the scheme reads the tenant from that claim, and every route behind the scheme runs in the
attached database named `tenant_<value>`:

```sql
ATTACH 'acme.db' AS tenant_acme;       -- for tokens with "org": "acme"
ATTACH 'globex.db' AS tenant_globex;   -- for tokens with "org": "globex"
-- each has its own table: CREATE TABLE tenant_acme.orders (id INTEGER, item VARCHAR), and so on

CREATE AUTH staff AS JWT ( SECRET getenv('JWT_SECRET'), TENANT_CLAIM 'org' );

CREATE ROUTE orders GET '/orders' REQUIRE staff AS
SELECT id, item FROM orders ORDER BY id;     -- tenant_acme.orders for acme, tenant_globex.orders for globex
```

The tenant comes only from the verified token, never from a header or a parameter. A token whose claim is missing or
names no attached database gets **403** `{"detail":"No database for this account"}`.

[API keys](api-keys.md) work too. A key has no claims of its own, so its subject is the tenant, and the only value for
`TENANT_CLAIM` is `'sub'`:

```sql
CREATE AUTH ingest AS API_KEY ( TENANT_CLAIM 'sub' );
FROM quackapi_create_api_key('ingest', 'acme', name := 'nightly import');   -- works in tenant_acme
```

`BASIC` and `HMAC` schemes have no tenants.

- A claim value may use letters, digits, `_` and `-`, up to 64 characters, and must match the attached name exactly,
  capitals included.
- **Another tenant's database is refused** with **403** wherever the SQL names it, also through a parameter, as in
  `query_table($name)`. The answer does not say whether there is such a database. This holds for routes, streamed answers, event streams, WebSockets, GraphQL, table APIs,
  AI assistants' tools and nested `quackapi_selfdispatch` calls.
- Tables outside the tenants' databases are shared. Name them in full, such as `memory.main.products`: a bare name
  only ever means the tenant's own table.
- Attach at least one tenant before creating routes. Handlers and the API description are checked against the first
  one by name, so give every tenant the same tables.
- An [error page](headers-cookies-redirects.md#your-own-error-pages) reads the caller's own database once the caller is
  known, and the shared one before that, as for a 404. Name shared tables in full there too.
- Middleware that runs before the handler, and routes behind a scheme without `TENANT_CLAIM`, are not in a tenant's
  database and can read them all.
- [Row policies](policies.md) work as before. One bound to a tenant's table protects the table of that name in every
  tenant.

The separation covers attached databases, not files. So a route that runs its caller's SQL (`AS $sql`) is refused
behind such a scheme, and a handler must not pass request values to functions that open files or run SQL text, such as
`read_csv($path)` or `query($text)`. Functions that list metadata, such as `duckdb_tables()`, still show the names in
every database, so keep them out of these routes.

`query_table($name)` takes the names of tables and views only: no files, none of DuckDB's own lists, and none of
quackapi's own tables, which hold the kept answers of every tenant. `pragma_storage_info($name)` and
`duckdb_table_sample($name)` follow the same rule. A caller can still name any shared table there, such
as one that you made for the access log.

---

## Passwords

`quackapi_hash_password(password)` makes a salted PBKDF2-SHA256 hash with 600,000 rounds, and
`quackapi_verify_password(password, hash)` checks one. The format is Django's `pbkdf2_sha256`, so hashes from a
Django app work as they are.

```sql
CREATE TABLE users (name VARCHAR PRIMARY KEY, password VARCHAR NOT NULL);
INSERT INTO users VALUES ('ann', quackapi_hash_password('correct horse'));

CREATE ROUTE sign_in POST '/sign-in' ENVELOPE object AS
SELECT CASE WHEN quackapi_verify_password($password, (SELECT password FROM users WHERE name = $name))
            THEN 'welcome ' || $name
            ELSE quackapi_error(401, 'Wrong name or password') END AS message;
```

Look the hash up inside the call, as here. For a name that does not exist it is then `NULL`, which answers `false` after
as long as a wrong password takes. With `WHERE name = $name AND quackapi_verify_password(...)` the quick answer would show
which names exist.

Send passwords in the body, never in the URL, and put a [`RATE LIMIT`](../reference/ddl.md) on the route: a hash is
slow on purpose, for you as well as for someone guessing.

---

## The Authorize button of `/docs`

`TOKEN_URL` names your route that turns a name and password into a token. `/docs` then offers both fields, calls that
route, and sends the token with every request it tries, as with FastAPI's `OAuth2PasswordBearer`:

```sql
CREATE TABLE members (name VARCHAR PRIMARY KEY, password VARCHAR);
INSERT INTO members VALUES ('ann', quackapi_hash_password('correct horse'));

CREATE AUTH session AS JWT ( SECRET 'at least 32 random bytes, not this', TOKEN_URL '/token' );

CREATE ROUTE token POST '/token' ENVELOPE object RATE LIMIT 5 PER 60
  PARAM username VARCHAR PARAM password VARCHAR AS
SELECT CASE WHEN quackapi_verify_password($password, (SELECT password FROM members WHERE name = $username))
            THEN quackapi_sign_token('session', {'sub': $username}::JSON, 3600)
            ELSE quackapi_error(401, 'Wrong name or password') END AS access_token,
  'bearer' AS token_type;
```

---

## Signing in is optional

`REQUIRE <scheme> OPTIONAL` lets visitors in without signing in. Their claims are `NULL`:

```sql
CREATE ROUTE greet GET '/greet' REQUIRE session OPTIONAL AS
SELECT 'Hello ' || coalesce($claims_sub, 'stranger') AS message;
```

A wrong or expired token in a header is still a 401, so that a client notices. An expired cookie counts as not signed
in, because the visitor cannot see it. Tables with a [row policy](policies.md) stay closed to a visitor who has not
signed in. It works on streams and [mounts](from-fastapi.md#the-statement) too.

It cannot go together with `SCOPE`, which asks for a credential. With [a database per
tenant](#one-database-per-tenant) a visitor still gets a 401, because there is no database to answer from.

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
FROM quackapi_create_api_key('site', 'alice');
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

- [API keys](api-keys.md) — scopes, expiry, quotas, rotating and revoking  
- [CREATE GROUP](groups.md) — shared auth on a prefix  
- [Policies](policies.md) — claims-keyed row filters and masks
