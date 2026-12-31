# OpenAPI, Swagger UI, and ReDoc

Every running server exposes a live OpenAPI 3.1 document and two interactive UIs. You do not register these routes yourself — they are built in.

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## Endpoints

| Path | What you get |
|------|----------------|
| `GET /openapi.json` | OpenAPI **3.1** document from the live route + auth registries |
| `GET /docs` | **Swagger UI** |
| `GET /redoc` | **ReDoc** |

These paths do **not** appear in `quackapi_routes()` (by design).

---

## Live check

```sql
CREATE ROUTE health GET '/health' AS SELECT 'ok' AS status;
SELECT * FROM quackapi_serve(8000);
```

```sh
curl -s http://127.0.0.1:8000/openapi.json | head -c 200
# {"openapi":"3.1.0", …}

curl -s -o /dev/null -w '%{http_code}\n' http://127.0.0.1:8000/docs
# 200  (HTML with swagger)

curl -s -o /dev/null -w '%{http_code}\n' http://127.0.0.1:8000/redoc
# 200  (HTML with redoc + /openapi.json)
```

Open in a browser:

- http://127.0.0.1:8000/docs  
- http://127.0.0.1:8000/redoc  

---

## What gets documented

Generated from:

- `quackapi_routes()` — paths, methods, params, status, tags, security  
- `quackapi_auths()` — `components.securitySchemes`  
- Group tags (from [CREATE GROUP](groups.md))

Path params in patterns use OpenAPI brace form (`/items/{id}`) in the document even when you registered `:id`.

---

## Describe a route

```sql
CREATE ROUTE get_book GET '/books/:id'
  SUMMARY 'Get one book'
  DESCRIPTION 'Answers 404 when there is none.'
  TAGS ('books', 'public')
  DEPRECATED
  PARAM id INTEGER
AS SELECT $id AS id;
```

What the document takes from the route without being told: the type, default, limits, pattern and allowed values of
each parameter, body fields as a JSON body, `BODY TYPE` and `BODY SCHEMA`, and the names and types of the columns in
the answer.

`RETURNS (…)` [declares the answer](response-formats.md#promise-the-columns-of-an-answer). `DESCRIPTION`, `EXAMPLE` and
`DEPRECATED` after a `PARAM` describe that parameter, and `HIDDEN` leaves out the parameter, or the whole route when it
stands on the route. Anything else goes in as JSON, merged over what quackapi writes (`null` removes a key):

```sql
CREATE ROUTE buy POST '/buy'
  OPENAPI '{"externalDocs": {"url": "https://docs.example/buy"}, "responses": {"402": {"description": "Pay first"}}}'
AS SELECT true AS ok;
```

### Errors

A route lists the errors that its clients can meet:

| Status | Listed when |
|---|---|
| 400 | the route is `IDEMPOTENT` and the key is missing or not valid |
| 401, with `WWW-Authenticate` | the route has `REQUIRE` |
| 403 | the caller lacks a `SCOPE`, or a policy denies a write to a [table API](table-api.md) |
| 409 | the handler writes and the row conflicts with another, or an `IDEMPOTENT` request is still running |
| 413 | the route has its own `max_request_bytes` |
| 415 | the route takes `BODY BLOB`, a `FILE`, or rows, as with `BODY ARROW` or `BODY CSV` |
| 422 | the request has anything to validate |
| 429, with `Retry-After` | the route has a `RATE LIMIT`, or its sign-in has an API key with a quota |
| `EMPTY STATUS` | the handler gives no row |

What the handler answers by itself is read from its SQL: `quackapi_error(404, 'No such book')` is listed as a 404 with
that message, and `CASE WHEN … THEN 200 ELSE 404 END AS response_status` as a 404 with the columns of the answer. A status
that the SQL computes is listed as `default`. A `quackapi_error` inside a macro is not seen; add it with `OPENAPI`.
Failures of the server, such as a 500 or a 504, are not listed.

### Named types

A user-defined `ENUM` or `STRUCT` type is described once, in `components.schemas`, and client generators name their classes
after it:

```sql
CREATE TYPE genre AS ENUM ('fiction', 'science');
CREATE ROUTE by_genre GET '/by-genre' PARAM g genre AS SELECT $g AS genre;
-- "schema": {"$ref": "#/components/schemas/genre"}
```

DuckDB forgets the type's name and keeps what it consists of. So two types with exactly the same values or fields are
written without a name. Different types with one name, in two schemas, become `genre` and `genre_2`. Errors are
`HTTPValidationError`, as in FastAPI, and `HTTPError`; with `error_format := 'problem'`, both are `Problem`.

### Bodies

A body is listed as JSON, or as `multipart/form-data` for a route with an `UPLOAD` or a `FILE`. A route also reads simple fields from
[a form](request-bodies.md#form-urlencoded). FastAPI's documents list one kind of body too, and generated clients such as
openapi-python-client's do not work with two. To describe a form in place of JSON:

```sql
CREATE ROUTE sign_up POST '/sign-up'
  OPENAPI '{"requestBody": {"content": {"application/json": null, "application/x-www-form-urlencoded":
    {"schema": {"type": "object", "properties": {"name": {"type": "string"}}, "required": ["name"]}}}}}'
AS SELECT $name::VARCHAR AS name;
```

### The document itself

`quackapi_serve` takes `api_title`, `api_version` and `api_description` for the document itself, and
`docs := false` to serve neither the document nor the two pages.

---

## Move or change the pages

| Option of `quackapi_serve` | Does |
|---|---|
| `openapi := '{"servers": […], "info": {"contact": …}, "tags": […], "webhooks": …}'` | Merged into the document |
| `docs_url`, `redoc_url`, `openapi_url` | Another address for each; `''` turns one off |
| `docs_assets := '/files/swagger'` | Loads Swagger UI and ReDoc from there instead of unpkg.com, for a network without internet access |
| `swagger_ui_parameters := '{"docExpansion": "none"}'` | [Swagger UI's own settings](https://swagger.io/docs/open-source-tools/swagger-ui/usage/configuration/) |

---

## Tips

- Create routes **before or after** serve — the document always reflects the current registry.  
- Use groups’ `tags=` so Swagger groups endpoints by version or domain.  
- `REQUIRE` auth surfaces as security requirements on those operations.

---

## Next

- [DDL reference](../reference/ddl.md)  
- [FastAPI parity](../fastapi-parity.md)
