# Routes as tools for AI assistants

Add `MCP TOOL '<description>'` to a route and assistants that speak the
[Model Context Protocol](https://modelcontextprotocol.io) (Claude, and most coding agents) can call it. The server
answers them at `POST /mcp`. There is nothing to install or start.

```sql
CREATE TABLE orders AS SELECT 1 AS id, 'acme' AS customer, 12.50::DECIMAL(10,2) AS total;

CREATE ROUTE order_get GET '/orders/:id'
  ENVELOPE object EMPTY STATUS 404
  MCP TOOL 'Look up one order by its number'
  PARAM id INTEGER GE 1
  AS SELECT * FROM orders WHERE id = $id::INTEGER;

SELECT * FROM quackapi_serve(8000);
```

Connect an assistant, for example Claude Code:

```sh
claude mcp add --transport http orders http://127.0.0.1:8000/mcp
```

Or call it by hand:

```sh
curl -s http://127.0.0.1:8000/mcp -H 'Content-Type: application/json' -d '
  {"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"order_get","arguments":{"id":1}}}'
# {"jsonrpc":"2.0","id":1,"result":{"content":[{"type":"text","text":"{\"id\":1,\"customer\":\"acme\",\"total\":12.50}"}],"isError":false}}
```

## What is offered

Only routes with the clause. `/mcp` does not exist until there is one, and replacing a route without the clause
withdraws it. List them with:

```sql
SELECT name, mcp_tool FROM quackapi_routes() WHERE mcp_tool IS NOT NULL;
```

- The **tool name** is the route name: letters, digits, `_` and `-`, at most 64 characters.
- The **description** is how the assistant decides when to call the route. Say what it returns and when to use it.
- The **arguments** are the route's path, query and body parameters, with the types, bounds and defaults that
  `/openapi.json` shows. A route with `BODY TYPE`, `BODY SCHEMA` or `$body` takes the whole body as one argument
  named `body`.
- **Header and cookie parameters are not arguments.** The route reads them from the assistant's own request, so set
  them where you configure the connection. The model can neither see nor choose them.
- A `GET` route whose SQL only reads is marked read-only, which some assistants use to skip a confirmation. A `SELECT`
  that calls a function with side effects also counts as reading, so give such a route another method.

The list of tools, like `/openapi.json`, is visible to anyone who can reach the server, unless every tool needs
[a provider's token](#signing-in-with-oauth). Calling one is not.

`HEAD` routes, `BODY BLOB`, and `FORMAT parquet`, `arrow` or `binary` cannot be tools; `CREATE ROUTE` says so.

## Who may call

A tool call becomes the HTTP request the route already answers, and takes the same path: `REQUIRE`, rate limits,
middleware, row access and masking policies, `PARAM` checks and time limits all apply, and the access log records
it as a request to that route. Give the assistant the credential of the person or service it acts for:

```sql
CREATE AUTH keys AS API_KEY;
SELECT * FROM quackapi_add_api_key('keys', 'k-acme', 'acme');

CREATE ROW ACCESS POLICY own_orders AS (customer VARCHAR) RETURNS BOOLEAN USING (customer = $claims_sub);
ALTER TABLE orders ADD ROW ACCESS POLICY own_orders ON (customer);

CREATE ROUTE my_orders GET '/orders' REQUIRE keys
  MCP TOOL 'The signed-in customer''s orders'
  AS SELECT * FROM orders;
```

```sh
claude mcp add --transport http orders http://127.0.0.1:8000/mcp --header 'X-API-Key: k-acme'
```

A refused or invalid call comes back as a tool result with `isError`, holding the status and the route's own message
(`HTTP 422`, then the validation detail), so the assistant can correct itself and try again.

## Signing in with OAuth

Assistants such as Claude on the web cannot send a header you choose, but can sign their user in with OAuth. For that,
protect the tools with a [provider's tokens](auth.md#tokens-from-an-identity-provider):

```sql
CREATE AUTH login AS JWT (
  JWKS 'https://your-tenant.auth0.com/.well-known/jwks.json', ALGORITHM RS256,
  ISSUER 'https://your-tenant.auth0.com/',
  AUDIENCE 'https://orders.example/mcp'
);

CREATE ROUTE my_orders GET '/orders' REQUIRE login
  MCP TOOL 'The signed-in customer''s orders'
  AS SELECT * FROM orders WHERE customer = $claims_sub;
```

The assistant is then given only the address, `https://orders.example/mcp`. Its first request is answered with 401 and
the way to your provider (`/.well-known/oauth-protected-resource`), it opens the provider's login page, and it comes back
with a token for that person. Every call runs with that person's claims.

- If every tool requires a provider's token, the assistant has to sign in to connect, and strangers cannot list the
  tools. If some tools do not, it signs in at the first call that needs it.
- `AUDIENCE` should be the address of `/mcp` as users type it, because assistants ask the provider for a token for that
  address. If your provider only issues tokens for an identifier of its own, use that identifier.
- The server also has to tell assistants its own address. It uses `AUDIENCE` when that ends in `/mcp`, and otherwise the
  request's `Host`, with `https` (`http` on localhost). Behind [a proxy](running-a-server.md), pass `Host` on.
- `SCOPE 'orders:read profile'` in `CREATE AUTH` names scopes the assistant should ask for. It does not check them:
  compare `$claims_scope` in the handler if a route needs one.
- Use one provider for all tools. Assistants generally sign in to the first one listed.

What the provider has to do:

- Issue access tokens that are JWTs with the `iss` and `aud` above. Google's are not, so Google cannot be used directly.
- Know the assistant: by dynamic client registration, by client ID metadata documents, or because you registered it
  and typed its client ID into the assistant. For Claude, the redirect address to register is
  `https://claude.ai/api/mcp/auth_callback`; [Anthropic's page](https://claude.com/docs/connectors/building/authentication)
  has the details.

This is tested with the official MCP Python client and a stand-in provider, not with a real provider or a hosted
assistant.

## Before you change a tool

[`examples/agent-replay`](../../examples/agent-replay/README.md) reads Claude Code transcripts, asks your routes the same
things before and after a change, and shows which past calls would now fail or get another answer.

## Web pages

A request that carries an `Origin` header, as every POST from a web page does, is refused with 403 unless `cors_origins` lists
that origin by name. `cors_origins := '*'` does not count, and neither does a page on the server's own address:
otherwise any site you visit could call the tools of a server on your machine.

## Limits

- The whole answer goes to the model. Put a `LIMIT` in routes that can return many rows.
- quackapi does not issue OAuth tokens itself: signing in needs an identity provider. Without one, give the assistant
  an API key or bearer token.
- Only tools: no MCP resources, prompts or change notifications.
- MCP revisions 2026-07-28, 2025-11-25, 2025-06-18 and 2025-03-26 are spoken, over HTTP. Only 2025-03-26 has batches,
  so only without another `MCP-Protocol-Version` may a request hold up to 100 messages in an array.
- If your app has its own route at `/mcp`, that route answers and the built-in endpoint is off.

## Or the `duckdb_mcp` extension?

[`duckdb_mcp`](https://duckdb.org/community_extensions/extensions/duckdb_mcp.html) also serves MCP from DuckDB, and
does more of the protocol: stdio, resources and prompts. Use it to give an assistant the database itself. It runs its
own server, on its own port, with SQL written separately from your routes and
[one token shared by every caller](https://duckdb-mcp.readthedocs.io/en/latest/guides/security/), so quackapi's
sign-in, row policies and validation do not apply to it. Use `MCP TOOL` when the assistant should have what an API
client has, and no more.
