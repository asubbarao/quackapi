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

The list of tools, like `/openapi.json`, is visible to anyone who can reach the server. Calling one is not.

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

## Web pages

A request that carries an `Origin` header, as every POST from a web page does, is refused with 403 unless `cors_origins` lists
that origin by name. `cors_origins := '*'` does not count, and neither does a page on the server's own address:
otherwise any site you visit could call the tools of a server on your machine.

## Limits

- The whole answer goes to the model. Put a `LIMIT` in routes that can return many rows.
- Sign-in is by a header the assistant is configured with (API key or bearer token). The OAuth login that MCP
  describes for hosted assistants is not built.
- Only tools: no MCP resources, prompts or change notifications.
- MCP revisions 2026-07-28, 2025-11-25, 2025-06-18 and 2025-03-26 are spoken, over HTTP.
- If your app has its own route at `/mcp`, that route answers and the built-in endpoint is off.

## Or the `duckdb_mcp` extension?

[`duckdb_mcp`](https://duckdb.org/community_extensions/extensions/duckdb_mcp.html) also serves MCP from DuckDB, and
does more of the protocol: stdio, resources and prompts. Use it to give an assistant the database itself. It runs its
own server, on its own port, with SQL written separately from your routes and
[one token shared by every caller](https://duckdb-mcp.readthedocs.io/en/latest/guides/security/), so quackapi's
sign-in, row policies and validation do not apply to it. Use `MCP TOOL` when the assistant should have what an API
client has, and no more.
