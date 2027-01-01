# DDL reference — every CREATE noun

Grammar below is taken from the parser extensions in `src/`. Examples were run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

Drop forms exist for each noun unless noted.

What holds for all of them:

- **Names** are case-insensitive, as in SQL: `DROP ROUTE Items` drops `items`. A name with a dash, a space or another
  sign goes in double quotes: `CREATE QUEUE "to-send"`.
- **Texts** can be written as `'…'`, `E'…'` or `$$…$$`.
- **Clauses** stand in any order between the head of the statement and `AS`, each of them once. Only `TAGS` and `PARAM`
  repeat.
- **Transactions**: a `CREATE`, `ALTER` or `DROP` counts at once, for every connection, also before `COMMIT`. `ROLLBACK`
  takes it back. One connection at a time can have such changes open. A definition can use a table only after the
  transaction that creates the table has committed.
- `IF NOT EXISTS` and `IF EXISTS` do not exist. `CREATE OR REPLACE` can run again without an error.

---

## 1. CREATE ROUTE

```sql
CREATE [OR REPLACE] ROUTE <name> <METHOD> '<pattern>'
  [STATUS <n>]
  [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scope> …']
  [CORS '<origins>'|'*'|'none']
  [RETURNS (<column> <type> [NOT NULL], …)]
  [RATE LIMIT <n> PER <seconds> [BY ip|token|key]]
  [FORMAT json|ndjson|csv|parquet|arrow|binary|sse]
  [ENVELOPE array|object]
  [CACHE [TTL <seconds>|'30s'|'5m']]
  [PAGINATE BY <column> [ASC|DESC] [, …] [LIMIT <n> [MAX <m>]]]
  [EMPTY STATUS <n> [BODY '<json>']]
  [TIMEOUT <n>|'30s'|'5m'|'1h']
  [GROUP <group> | IN GROUP <group>]
  [MCP TOOL '<description>']
  [ASYNC [(queue = <name>, timeout = '1h', keep = '24h')]]
  [IDEMPOTENT [(header = '<name>', required = true, keep = '24h', shared_keys = true)]]
  [BODY SCHEMA '<json-schema>']
  [BODY TYPE '<duckdb-json-structure>']
  [BODY BLOB | BODY ARROW [(<name> <type>, …)] | BODY <format>[, <format> …] (<name> <type>, …)]
  [SUMMARY '<text>'] [DESCRIPTION '<text>'] [TAGS ('<tag>', …)] [DEPRECATED]
  [HIDDEN] [OPENAPI '<json>']
  [PARAM <name> [<type>] [HEADER|COOKIE|QUERY [wire-name]]
         [DEFAULT <lit>] [GE|GT|LE|LT <n>] [MIN_LENGTH|MAX_LENGTH <n>] [PATTERN '<regex>']
         [MULTIPLE_OF <n>] [MIN_ITEMS|MAX_ITEMS <n>]
         [DESCRIPTION '<text>'] [EXAMPLE '<value>'] [DEPRECATED] [HIDDEN] …]
  [PARAM <name> UPLOAD | UPLOAD[] | FILE | FILE[] …]
  [WITH (timeout_sec [=|:=] <n>|'30s', stream [=|:=] true, max_request_bytes := <n>, extra := 'forbid')]
  AS <select-or-dml> | $$ <statement>; … $$;

DROP ROUTE <name>;
```

| Piece | Rules |
|-------|--------|
| **METHOD** | `GET`, `POST`, `PUT`, `DELETE`, `PATCH`, `HEAD` |
| **pattern** | Quoted. Must start with `/` unless the route is in a GROUP (relative join allowed). Captures: `:id` or `{id}` → `$id`, and `{rest:path}` at the end for the rest of the path. The most specific pattern wins |
| **STATUS** | Integer 200–599. Default 200 |
| **REQUIRE** | Auth scheme name (checked at request time). `OPTIONAL` also [lets visitors in who have not signed in](../guide/auth.md#signing-in-is-optional) |
| **SCOPE** | What the key or token must be allowed to do, separated by spaces; it needs all of them, or the answer is 403. See [scopes](../guide/api-keys.md#scopes) |
| **CORS** | Sites whose pages may read this route, instead of the [group's or server's list](../guide/running-a-server.md#which-sites-and-hosts-may-use-it) |
| **RETURNS** | The [columns of the answer](../guide/response-formats.md#promise-the-columns-of-an-answer), checked when the route is created and on each request. `NOT NULL` makes a NULL there a 500 |
| **RATE LIMIT** | Fixed-window limit; `BY ip` is the default and counts an IPv6 /64 network as one client; `BY token` / `BY key` use the authenticated subject or credential digest. Exceeding the limit returns `429` with `Retry-After`. |
| **FORMAT** | Response body for row data: `json` (default, array of objects), `ndjson` (`application/x-ndjson`), `csv` (`text/csv`), `parquet` (`application/vnd.apache.parquet` file bytes, magic `PAR1`), `arrow` (Arrow IPC stream using the vendored nanoarrow encoder, `application/vnd.apache.arrow.stream`, magic `0xFFFFFFFF`). Explicit `ndjson`/`csv`/`parquet`/`arrow` win over `Accept`; default/`json` allows Accept negotiation (`application/x-ndjson`, `application/jsonl`, `text/csv`, `application/vnd.apache.parquet`, `application/parquet`, `application/vnd.apache.arrow.stream`, `application/vnd.apache.arrow.file`). `sse` sends [server-sent events](../guide/stream.md#events-from-a-route). `binary` sends one row’s `body` BLOB unchanged, with optional `content_type` (default `application/octet-stream`). It requires exactly one row and rejects invalid content types. Column modes `html`/`text` apply to other formats. |
| **ENVELOPE** | JSON shape for `FORMAT json`: `array` (default, `[{…}]`) or `object` (exactly one row → `{…}`; 0 rows → `null` unless `EMPTY STATUS`; >1 rows → 500). Only valid with `FORMAT json`. OpenAPI advertises `type: object` when set. |
| **EMPTY STATUS** | When the handler returns **0 rows**, respond with this HTTP status instead of success `STATUS` + `[]`/`null`. Optional `BODY '<json>'`, which must be JSON (default `{"detail":"Not Found"}`). Works with array or object envelope. Listed in OpenAPI responses. |
| **CACHE** | Keep the answer in memory until its data changes, or for the `TTL`. GET and HEAD. See [cached answers](../guide/cache.md) |
| **PAGINATE** | One page at a time, with a `Link` header to the next. GET. See [pages](../guide/pagination.md) |
| **TIMEOUT** / **WITH (timeout_sec)** | How long the handler may run before the client gets a 504, and how long one socket read or write may take, in seconds (also `'30s'` / `'5m'` / `'1h'`, max 24h). Without it the server's `query_timeout_ms`, `read_timeout_sec` and `write_timeout_sec` apply, 30 seconds each. Synonyms: `TIMEOUT 180` or `WITH (timeout_sec := 180)`. |
| **GROUP / IN GROUP** | Join group prefix + inherit auth/tags |
| **MCP TOOL** | Offer the route to AI assistants at `POST /mcp`. The description is required. See [routes as tools](../guide/mcp-tools.md) |
| **ASYNC** | Answer 202 with a job id at once and run the handler in the background. Status at `/jobs/<id>`, answer at `/jobs/<id>/result`; `DELETE /jobs/<id>` cancels it. Options: `queue`, `timeout`, `keep`, `priority`. It can run more than once. See [background jobs](../guide/background-jobs.md) |
| **IDEMPOTENT** | A repeated request with the same `Idempotency-Key` gets the first answer. `POST`, `PUT`, `PATCH`, `DELETE`; needs `REQUIRE` unless `shared_keys = true`. See [repeating a request safely](../guide/idempotency.md) |
| **BODY SCHEMA** | Quoted JSON Schema string; the `json_schema` extension is loaded when the route is created (from [Query.Farm's repository](../guide/install.md#extensions-that-quackapi-can-use)); may appear before or after PARAM |
| **BODY TYPE** | Quoted DuckDB `json_transform` structure; native typed body validation; may appear before or after PARAM |
| **PARAM** | Zero or more. Any DuckDB type, also `DECIMAL(10,2)`, an `ENUM` by name, `VARCHAR[]` (repeated query or form values) and `STRUCT(…)` (JSON bodies). `PATTERN` is an RE2 regular expression. JSON body VARIANT values preserve their JSON value kinds; text-wire values remain strings. Native default literal types are retained. Numeric/length constraints require matching value kinds. |
| **SUMMARY**, **DESCRIPTION**, **TAGS**, **DEPRECATED** | Shown in [the API description](../guide/openapi.md#describe-a-route) |
| **WITH (stream)** | `stream := true` sends `FORMAT json`, `csv`, `ndjson` or `arrow` [while the query runs](../guide/response-formats.md#large-answers-sent-as-they-are-made), at any size |
| **PARAM … UPLOAD** | One [uploaded file](../guide/request-bodies.md#several-files-their-names-and-types), or with `UPLOAD[]` any number, as `STRUCT(filename, content_type, size, content)` |
| **PARAM … FILE** | The same [kept on disk](../guide/request-bodies.md#large-files-on-disk) until the request ends, as `STRUCT(filename, content_type, size, path)`. Also takes a request whose whole body is the file |
| **BODY ARROW, CSV, NDJSON, PARQUET** | The body is [rows](../guide/request-bodies.md#csv-ndjson-and-parquet-many-rows-at-once), which `quackapi_body()` reads. Several formats are chosen by `Content-Type`. POST, PUT and PATCH |
| **HIDDEN**, **OPENAPI** | Leave the route out of the API description, or [add JSON to it](../guide/openapi.md#describe-a-route) |
| **WITH (extra)** | `'forbid'` answers 422 to query values and body fields that the route neither declares nor uses. A handler that reads `$body` may get any field, unless the route has `PARAM`s for them |
| **AS** | Any SQL returning a result; validated at CREATE time. Between `$$` and `$$`, [several statements in one transaction](../guide/routes-and-params.md#several-statements-in-one-route) |

**Example:**

```sql
CREATE ROUTE item GET '/items/:id'
  PARAM pretty BOOLEAN DEFAULT false
  AS
SELECT $id::INTEGER AS id, $pretty AS pretty;
```

**Object envelope + empty → 404:**

```sql
CREATE ROUTE health GET '/api/health'
  ENVELOPE object
  AS SELECT 'ok' AS status, 'sd-shelf' AS service;
-- GET → {"status":"ok","service":"sd-shelf"}

CREATE ROUTE get_doc GET '/documents/:id'
  ENVELOPE object
  EMPTY STATUS 404 BODY '{"detail":"Not Found"}'
  AS SELECT * FROM documents WHERE id = $id::INTEGER;
-- 1 row → {…}; 0 rows → 404 {"detail":"Not Found"}
```

**A handler that needs longer than 30 seconds:**

```sql
CREATE ROUTE chrome_exhaust POST '/chrome/exhaust'
  PARAM url_prefix VARCHAR
  WITH (timeout_sec := 180)
  AS SELECT chrome_exhaust($url_prefix) AS result;
-- equivalent: … TIMEOUT 180 AS SELECT …
```

**Response control columns:** `html`, `text`, `location`, `set_cookie` / `set-cookie`, `response_status`, `response_headers` — see [headers guide](../guide/headers-cookies-redirects.md).

---

## 2. CREATE AUTH

```sql
CREATE [OR REPLACE] AUTH <name> AS API_KEY [ ( HEADER|QUERY|COOKIE '<name>' | TENANT_CLAIM 'sub' [, …] ) ];

-- user name and password, checked against your own table
CREATE [OR REPLACE] AUTH <name> AS BASIC ( SELECT <hash> [, <claim>, …] FROM … WHERE … = $username );

-- tokens signed with a shared secret
CREATE [OR REPLACE] AUTH <name> AS JWT (
  SECRET '<secret>' [, ALGORITHM HS256]
  [, ISSUER '<iss>'] [, AUDIENCE '<aud>'] [, AUDIENCE_CLAIM '<claim>'] [, COOKIE '<name>'] [, LEEWAY <seconds>]
  [, TENANT_CLAIM '<claim>']
  [, TOKEN_URL '<path>']
);

-- tokens signed by an identity provider
CREATE [OR REPLACE] AUTH <name> AS JWT (
  JWKS '<https address>', ALGORITHM RS256 | ES256, ISSUER '<iss>', AUDIENCE '<aud>'
  [, AUDIENCE_CLAIM '<claim>'] [, COOKIE '<name>'] [, LEEWAY <seconds>] [, REFRESH <seconds>]
  [, SCOPE '<scopes>'] [, TENANT_CLAIM '<claim>']
);

-- signed webhooks from another service
CREATE [OR REPLACE] AUTH <name> AS HMAC (
  STYLE standard | stripe | github | slack, SECRET '<secret>' [, PREVIOUS_SECRET '<secret>']
  [, HEADER '<header-name>']   -- github only
  [, TOLERANCE '5m']           -- 1 second to 1 hour, not github
);

-- quackapi signs AI assistants in itself
CREATE [OR REPLACE] AUTH <name> AS OAUTH SERVER (
  ISSUER '<https address of this server>', USERS <a BASIC auth or a LOGIN>
  [, EXPIRES <seconds>] [, TENANT_CLAIM '<claim>']
);

DROP AUTH <name>;
```

| Kind | Default header | Notes |
|------|----------------|-------|
| `API_KEY` | `X-API-Key` | Keys from `quackapi_create_api_key` (only the SHA-256 is stored). See [API keys](../guide/api-keys.md) |
| `BASIC` | `Authorization` (Basic) | The query's first column is a hash from `quackapi_hash_password`; the others are claims |
| `JWT` with `SECRET` | `Authorization` (Bearer) | HS256. `quackapi_sign_token` signs for it |
| `JWT` with `JWKS` | `Authorization` (Bearer) | RS256 or ES256, one per scheme. Keys are fetched from the address and cached |
| `OAUTH SERVER` | `Authorization` (Bearer) | Its own tokens, for the address `<ISSUER>/mcp`. `EXPIRES`: how long an assistant may go unused, 3600 to 7776000 seconds, default 30 days. See [Signing in with OAuth](../guide/mcp-tools.md#signing-in-with-oauth) |

| JWT option | Meaning |
|---|---|
| `ISSUER`, `AUDIENCE` | `iss` must equal the first, `aud` must be or contain the second. Required with `JWKS` |
| `AUDIENCE_CLAIM` | Check this claim in place of `aud` (Cognito access tokens: `client_id`) |
| `COOKIE` | Read the token from this cookie when there is no bearer token. Writes and WebSockets then need a known `Origin` |
| `TENANT_CLAIM` | Also for `OAUTH SERVER`, and for `API_KEY` as `'sub'`. Run each request in the attached database `tenant_<value of this claim>`, and refuse the other tenants'. See [one database per tenant](../guide/auth.md#one-database-per-tenant) |
| `LEEWAY` | Clock difference allowed on `exp` and `nbf`, 0 to 300 seconds, default 0 |
| `TOKEN_URL` | Your route that gives out tokens, for [the Authorize button of `/docs`](../guide/auth.md#the-authorize-button-of-docs) |
| `REFRESH` | Fetch the keys again after this many seconds, 1 to 86400, default 600 |
| `SCOPE` | With `JWKS`: scopes that [AI assistants](../guide/mcp-tools.md#signing-in-with-oauth) ask the provider for. Not checked on tokens |

Every secret here, in `CREATE LOGIN` and in `CREATE WEBHOOK` is a quoted string or `getenv('<NAME>')`, which reads an
environment variable. See [keep the secret out of your SQL](../guide/auth.md#keep-the-secret-out-of-your-sql).

See the [auth guide](../guide/auth.md).

### CREATE LOGIN

```text
CREATE [OR REPLACE] LOGIN <name> AT '<path>' (
  <provider>, CLIENT_ID '<id>' [, CLIENT_SECRET '<secret>'],
  CALLBACK '<full address>', SESSION <auth>
  [, ALLOW ( SELECT ... $claims_sub ... )]
  [, SCOPE '<scopes>'] [, CLAIMS '<a, b AS c>'] [, RETURN_TO '<path>'] [, EXPIRES <seconds>]
);
-- <provider> is one of
--   ISSUER '<iss>' [, ALGORITHM RS256 | ES256]
--   PROVIDER github
--   AUTHORIZE_URL '<address>', TOKEN_URL '<address>', USER_URL '<address>', SUBJECT '<member>'
--     [, EMAILS_URL '<address>'] [, SECRET_IN header | body]
DROP LOGIN <name>;
```

Signs browsers in with an OpenID Connect provider (`ISSUER`), with GitHub, or with another OAuth 2.0 provider whose API
says who the user is. `ALLOW` returns a row for a user who may enter. Adds the routes `<name>_login` at `AT` and `<name>_callback` at the
path of `CALLBACK`. `SESSION` names a `JWT` scheme with a `SECRET` and a `COOKIE`. See
[Signing in from a browser](../guide/auth.md#signing-in-from-a-browser).

**Example:**

```sql
CREATE AUTH site AS API_KEY;
CREATE AUTH jwt_auth AS JWT ( SECRET 'conformance-secret' );
```

---

## 3. CREATE GROUP / CREATE API GROUP

```sql
CREATE [OR REPLACE] [API] GROUP <name>
  WITH (
    prefix='/absolute/path'
    [, auth=<auth-name> | require=<auth-name>]
    [, scope='<scope> …']
    [, tags='csv,tags']
  );

-- Keyword form (no WITH):
CREATE [OR REPLACE] API GROUP <name>
  PREFIX '/p'
  [TAGS 't']
  [REQUIRE <auth>] [SCOPE '<scope> …'];

DROP [API] GROUP <name>;
```

`CREATE GROUP` and `CREATE API GROUP` are synonyms. `auth=` and `require=` are synonyms.

`OR REPLACE` also changes the routes, streams and static folders that are in the group; `DROP GROUP` leaves them as they
are. See [Changing a group](../guide/groups.md#changing-a-group).

**Example:**

```sql
CREATE GROUP v1 WITH (prefix='/api/v1', auth=api, tags='items,v1');
CREATE ROUTE items_list GET '/items' GROUP v1 AS SELECT 1 AS id;
```

---

## 4. CREATE API FOR TABLE

```sql
CREATE [OR REPLACE] API FOR TABLE <table>
  [AT '<base_path>']
  [KEY '<column>']
  [WRITABLE [(CREATE | REPLACE | UPDATE | DELETE [, ...])]]
  [REQUIRE <auth>] [SCOPE '<scope> …'] [READ SCOPE '<scope> …'] [WRITE SCOPE '<scope> …']
  [[IN] GROUP <group>];

DROP API FOR TABLE <table>;
```

| Clause | Default | Constraint |
|--------|---------|------------|
| table | — | A table or view in the schema `main`, as a bare name or `"quoted""ident"`. For another schema or database, make a view in `main` |
| `AT` | `'/<table>'` | Quoted path starting with `/` |
| `KEY` | `'id'` | Bare identifier → path param |
| `WRITABLE` | read-only | Needs a table, and a `KEY` that is the primary key or has its own unique index. Without a list, all four |
| `REQUIRE` | the group's auth, or none | An existing `CREATE AUTH`; protects every generated route |
| `SCOPE`, `READ SCOPE`, `WRITE SCOPE` | none | Scopes for every route, for the list and get routes, and for the routes that write |
| `GROUP` | none | An existing `CREATE GROUP`; adds its prefix, auth and tags |

The clauses after the table may come in any order.

| Route | Name | Made when |
|-------|------|-----------|
| `GET <base>` | `<table>_list` | always |
| `GET <base>/:<key>` | `<table>_get` | always |
| `POST <base>` → 201 | `<table>_create` | `WRITABLE`, or `CREATE` listed |
| `PUT <base>/:<key>` | `<table>_replace` | `WRITABLE`, or `REPLACE` listed |
| `PATCH <base>/:<key>` | `<table>_update` | `WRITABLE`, or `UPDATE` listed |
| `DELETE <base>/:<key>` → 204 | `<table>_delete` | `WRITABLE`, or `DELETE` listed |

The list route takes `limit` (default 100, maximum 1000), `offset`, `after`,
`sort` and a filter for each column. Any other query parameter answers 422.

`OR REPLACE` also removes the generated routes that the new statement does not
ask for. It never replaces a route of yours that has one of these names: that is an error. `DROP API FOR TABLE` removes them all.

**Example:**

```sql
CREATE API FOR TABLE documents AT '/api/documents' KEY 'doc_id' WRITABLE REQUIRE keys;
```

Filters, request bodies, errors and policies: [table API guide](../guide/table-api.md).

---

## 5. CREATE GRAPHQL FOR TABLE

Puts tables, views and routes in the schema at `/graphql`. Nothing is served there until you name something. What the
fields are and how policies apply is in the [GraphQL guide](../guide/graphql.md).

```sql
CREATE [OR REPLACE] GRAPHQL FOR TABLE <table> [WRITABLE [(CREATE, UPDATE, DELETE)]] [, <table> ...];
CREATE [OR REPLACE] GRAPHQL FOR ROUTE <route> [, <route> ...];

DROP GRAPHQL FOR TABLE <table> [, <table> ...];
DROP GRAPHQL FOR ROUTE <route> [, <route> ...];
DROP GRAPHQL ALL;   -- nothing is served at /graphql again
```

| Piece | Rules |
|-------|--------|
| **table** | A table or view in the schema `main` |
| **WRITABLE** | Adds the mutations, or only those in the list. Needs a primary key of one column |
| **route** | An existing route that answers with JSON |
| **DROP … ALL** | Empties `/graphql`; GraphQL routes and relations stay |

```sql
CREATE GRAPHQL FOR TABLE users, posts WRITABLE (CREATE, UPDATE);
```

`SET GLOBAL quackapi_graphql_allow_all = true` opens every table in `main` to every caller, for reading.
Quackapi's own tables, which hold job results and other stored answers, stay out.

### CREATE GRAPHQL RELATION

Relates two tables that have no foreign key, or renames the fields that a foreign key made.

```sql
CREATE [OR REPLACE] GRAPHQL RELATION <field> ON <table> (<column> [, ...])
  REFERENCES <table> (<column> [, ...])
  [INVERSE <field>];

DROP GRAPHQL RELATION <field> ON <table>;
```

### CREATE GRAPHQL ROUTE

An API of its own, apart from what is served at `/graphql`.

```sql
CREATE [OR REPLACE] GRAPHQL ROUTE <name>
  POST '<path>'
  FROM <table> [WRITABLE [(...)]] | ROUTE <route> [, ...]
  [REQUIRE <auth>] [SCOPE '<scope> …']
  [LIMIT <n>]
  [WITH (max_depth = <n>, max_rows = <n>, introspection = true | false)];

DROP GRAPHQL ROUTE <name>;
```

| Piece | Rules |
|-------|--------|
| **path** | Absolute; not `/graphql` or `/graphql/schema`; one GraphQL route per path |
| **REQUIRE** | An existing auth scheme |
| **SCOPE** | [Scopes](../guide/api-keys.md#scopes) that the key or token needs, for the schema too |
| **LIMIT** | Rows in a list when the query gives no `limit` (default 100) |
| **WITH** | [Limits](../guide/graphql.md#limits) of this API, instead of the settings |

It answers at `<path>`, `<path>/schema` and `<path>/schema.graphql`.

List them with [`quackapi_graphql_tables()`, `quackapi_graphql_relations()` and
`quackapi_graphql_routes()`](functions.md#other-registered-functions).

---

## 6. CREATE QUEUE

```sql
CREATE [OR REPLACE] QUEUE <name>
  [WITH (
     max_attempts=<n>,                 -- default 3; range 1..1000
     visibility_timeout='30s'|30,      -- s/m/h suffix or seconds
     backoff_base_seconds=<n>,         -- default 2; 0 = immediate
     keep='168h',                      -- delete done and dead jobs after this time; default: never
     run='sql',                        -- a running server runs the payloads as SQL
     at_once=<n>,                      -- with run='sql': default 4; range 1..256
     lane=<lane>,                      -- with run='sql': every job goes through this lane
     timeout='1h'                      -- with run='sql': time limit of one run
  )];

DROP QUEUE <name>;
```

Queue name: `[A-Za-z0-9_-]+`, in double quotes when it has a dash.

Creates durable table **`quackapi_jobs`** on first use. With `run='sql'`, `keep` is `'168h'` unless you say otherwise. See
[queues that run SQL](../guide/queue.md#queues-that-run-sql).

### CREATE LANE

```sql
CREATE [OR REPLACE] LANE <name> WITH (
  rate='10/1s',        -- at most this many starts in any such time
  at_once=<n>,         -- at most this many running
  retry_refused=<n>    -- after a 429, wait and send again up to n times; default 3
);

DROP LANE <name>;
```

`rate`, `at_once` or both. Limits everything that names it: `quackapi_selfdispatch`, `quackapi_get`, `quackapi_post`,
`quackapi_fetch`, `quackapi_fetch_events`, `quackapi_fetch_lines`, `quackapi_run`, `quackapi_run_lines` and SQL queues. A
new definition takes effect at once, also for those who wait. A lane that a queue uses cannot be dropped. See [lanes](../guide/self-dispatch.md#lanes-how-much-at-once).

### CREATE WEBHOOK

```sql
CREATE [OR REPLACE] WEBHOOK <name> [URL '<https address>'] SECRET 'whsec_<base64>'
  [WITH (timeout='10s', queue=webhooks, allow_http=true, allow_private_addresses=true)];

DROP WEBHOOK <name>;
```

The secret is 24 to 64 bytes in base64. Without `URL`, each message names its address. Send with
`quackapi_send_webhook`. Attempts are listed in the table `quackapi_webhook_attempts`. See [webhooks](../guide/webhooks.md#sending).

**Example:**

```sql
CREATE QUEUE emails WITH (max_attempts=5, visibility_timeout='30s');
```

---

## 7. CREATE STREAM

```sql
CREATE [OR REPLACE] STREAM <name> GET | WS '<path>'
  [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scope> …'] [CORS '<origins>'] [GROUP <group> | IN GROUP <group>]
  [WITH (interval='1s'|2|'250ms')]
  AS <select>;

DROP STREAM <name>;
```

| Rule | Detail |
|------|--------|
| Method | **GET** (Server-Sent Events) or **WS** (WebSocket; `WEBSOCKET` is an alias). `WSS` is rejected: TLS is the client's scheme, not a different stream |
| Path | Must start with `/` |
| interval | Polling period for long-lived streams |
| REQUIRE | Auth scheme checked before the stream opens; without it (or a group's) the stream is public |
| SCOPE | [Scopes](../guide/api-keys.md#scopes) that the key or token needs |
| GROUP | Join the group's prefix, auth and middleware |
| `$message` (WS) | A WS SELECT that uses it runs once per client message; without it the rows are pushed |

**Example:**

```sql
CREATE STREAM ticks GET '/ticks' AS
SELECT i AS id, 'tick' AS msg FROM range(3) t(i);
```

---

## 8. CREATE ROW ACCESS POLICY

```sql
CREATE [OR REPLACE] ROW ACCESS POLICY <name>
  AS (<col> [<type>] [, ...])
  RETURNS BOOLEAN
  USING (<boolean expression>);

ALTER TABLE <table>
  ADD [OR REPLACE] ROW ACCESS POLICY <name> ON (<col> [, ...]);

ALTER TABLE <table>
  DROP ROW ACCESS POLICY <name>;

DROP ROW ACCESS POLICY <name>;
```

The expression may use the policy's columns and `$claims_*`, and no other parameter: a request could set that. It is
checked when the policy is created. The table and the columns in `ALTER TABLE` must exist and have the policy's types.

**Example:**

```sql
CREATE ROW ACCESS POLICY tenant_isolation
  AS (tenant_id VARCHAR) RETURNS BOOLEAN
  USING (tenant_id = $claims_tenant OR $claims_role = 'admin');

ALTER TABLE pol_orders
  ADD ROW ACCESS POLICY tenant_isolation ON (tenant_id);
```

---

## 9. CREATE MASKING POLICY

```sql
CREATE [OR REPLACE] MASKING POLICY <name>
  ON <type>
  USING (<expression>);

ALTER TABLE <table>
  MODIFY COLUMN <col> SET MASKING POLICY <name>;

ALTER TABLE <table>
  MODIFY COLUMN <col> UNSET MASKING POLICY;

DROP MASKING POLICY <name>;
```

Inside `USING`, **`val`** is the original column value. Claims bind as `$claims_*`.

**Example:**

```sql
CREATE MASKING POLICY mask_email ON VARCHAR
  USING (CASE WHEN $claims_role = 'admin' THEN val ELSE '***' END);

ALTER TABLE pol_users
  MODIFY COLUMN email SET MASKING POLICY mask_email;
```

---

## 10. CREATE MIDDLEWARE

```sql
CREATE [OR REPLACE] MIDDLEWARE <name>
  BEFORE | AFTER [ALL] [GROUP <group>]
  AS <select>;

DROP MIDDLEWARE <name>;
```

`BEFORE` runs after route matching and authentication and before an ordinary
route handler or a stream. `AFTER` runs after the handler, or when the stream ends, and
`AFTER ALL` also for requests that were refused before that, such as a 401 or 404. Middleware returns an `allow`
boolean plus optional `status`, `body`, `header_name`, and `header_value`
control columns. See [SQL middleware](../MIDDLEWARE.md) for limits and the
execution paths that are intentionally separate.

---

## 11. CREATE ERROR HANDLER

```sql
CREATE [OR REPLACE] ERROR HANDLER FOR <400 to 599> | 4XX | 5XX | ANY
  AS <select>;

DROP ERROR HANDLER FOR <400 to 599> | 4XX | 5XX | ANY;
```

The `SELECT` reads `$status`, `$detail`, `$method`, `$path`, `$route`, `$request_id` and `$accept`, and answers in place
of the failed request. See [your own error pages](../guide/headers-cookies-redirects.md#your-own-error-pages).

---

## 12. CREATE MOUNT

```sql
CREATE [OR REPLACE] MOUNT <name> AT '<path>' TO 'http://<host>[:<port>][/<path>]' [, …]
  [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scope> …'] [CORS '<origins>']
  [WITH (header = '<name>: <value>' [, …], forward_credential = true, health = '<path>')];

DROP MOUNT <name>;
```

Sends requests that no route or stream here answers to another server, or to one of
[several](../guide/from-fastapi.md#several-servers-behind-one-mount). See
[moving over from a FastAPI app](../guide/from-fastapi.md).

---

## 13. CREATE STATIC

```sql
CREATE [OR REPLACE] STATIC <name> '<path>' FROM '<folder>'
  [REQUIRE <auth>] [SCOPE '<scopes>']
  [GROUP <group>]
  [WITH (fallback = true, download = true, max_age = '1h')];

DROP STATIC <name>;
```

Serves the files of a folder. See [static files](../guide/static-files.md).

---

## 14. CREATE HOOK

```sql
CREATE [OR REPLACE] HOOK <name> ON START|ON STOP
  AS <one statement>;

DROP HOOK <name>;
```

Runs SQL when a server starts or stops, with `$host`, `$port` and `$url`. See [hooks](../guide/hooks.md).

---

## Lifecycle reminder

| Object | Survives process restart? |
|--------|---------------------------|
| Routes, auth, groups, queues (options), lanes, webhooks, streams, policies, middleware, error handlers, mounts, GraphQL, static folders, hooks | **When you save them:** `FROM quackapi_save()` once, then `quackapi_serve(8000, restore := true)`. JWT, HMAC and webhook secrets are left out by default. See [Keep your API after a restart](../guide/after-a-restart.md) |
| `quackapi_jobs` rows, answers of `ASYNC` and `IDEMPOTENT` routes | **Yes** — normal tables in your `.db` file |
| Table data | **Yes** |

### Raw request bytes

`BODY BLOB` explicitly declares raw request input for POST, PUT or PATCH. The
request must use `Content-Type: application/octet-stream` (415 otherwise). The
reserved `$body` binds the exact native BLOB, including empty bodies, NUL, invalid
UTF-8 and literal backslashes; it never parses JSON or decodes BLOB escapes.
Path/query/header values named `body` cannot replace it. `PARAM body` (also refused with `BODY TYPE`), executable
SQL handlers, and combinations with `BODY TYPE` or `BODY SCHEMA` are rejected.
Authentication, middleware and request-size ceilings still apply: a route
inherits the 8 MiB default, and a larger upload opts in with
`WITH (max_request_bytes := <bytes>)`, bounded by the server's hard limit
(`quackapi_serve(..., max_request_bytes := <bytes>)` or
`SET quackapi_max_request_bytes`, up to 1 GiB). Other body
formats keep their existing validation. Octet-stream does not assert an image
media type; image metadata/validation belongs to the application's own contract.

```sql
-- INSERT, not CTAS: each request appends one upload to an existing table.
CREATE ROUTE raw_put PUT '/raw/:hash' BODY BLOB WITH (max_request_bytes := 33554432) AS
INSERT INTO raw_assets SELECT $hash, $body WHERE sha256($body) = $hash
RETURNING hash, octet_length(body) AS bytes;
-- The server's hard limit also defaults to 8 MiB; raise it too.
SELECT * FROM quackapi_serve(9495, max_request_bytes := 33554432);
```

From SQL, `quackapi_request` also takes a BLOB body, sent as the exact bytes:

```sql
SELECT status, decode(body) AS receipt
FROM quackapi_request('PUT', '/raw/a90a10503fbfc95789ff38a1bb5039cb71869ab9c0eb1cb51c4a9099f2933c6b',
                      '\x00\xFF\x41'::BLOB, headers := MAP {'Content-Type': 'application/octet-stream'});
```

Middleware on a `BODY BLOB` route also sees `$body` as the exact BLOB.

### Arrow request bodies

`BODY ARROW [(<name> <type>, ...)]` declares an Arrow IPC stream or file as the input of a POST, PUT or PATCH route.
Inside the handler, `quackapi_body()` is a table with its rows, which can be read more than once. The request must have
one of the Arrow media types that `Accept` takes (415 otherwise). Data that is not valid Arrow answers 422, and so do
declared columns that are missing and values that do not convert to the declared type. A file must start with its schema, as pyarrow, pandas and Polars
write it; the JavaScript library puts it only at the end, so send a stream from there. A client's extension types count
only where DuckDB can trust them (`arrow.uuid`, `arrow.bool8`, `geoarrow.wkb`, `HUGEINT` and `UHUGEINT`); others arrive
as the type they are stored in. Middleware sees `$body` as the exact BLOB. See
[the guide](../guide/request-bodies.md#arrow-many-rows-at-once) for an example with pyarrow.

### CSV, NDJSON and Parquet request bodies

`BODY CSV (<name> <type>, ...)`, `BODY NDJSON (...)` and `BODY PARQUET (...)` do the same for these formats, and a list
such as `BODY CSV, NDJSON, ARROW (...)` takes each of them. The columns are required, except for `BODY ARROW` alone. A body
of another `Content-Type` answers 415, and a row that does not fit 422 with its line and column. The body is written to a
[file on disk](../guide/request-bodies.md#large-files-on-disk) while it arrives, so middleware sees an empty `$body`. See
[the guide](../guide/request-bodies.md#csv-ndjson-and-parquet-many-rows-at-once).
