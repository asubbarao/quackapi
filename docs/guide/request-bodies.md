# Request bodies

Path, query, header, cookie, and body fields all bind into the same **`$name`** namespace. You do not declare a separate “body model class” — you use `$name` in SQL (and optionally a JSON Schema).

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## JSON body

Fields of a JSON object become parameters when the client sends `Content-Type: application/json`.

```sql
CREATE ROUTE create_user POST '/users' STATUS 201 AS
SELECT $name::VARCHAR AS name, $age::INTEGER AS age;
```

```sh
curl -X POST http://127.0.0.1:8000/users \
  -H 'Content-Type: application/json' \
  --data-binary '{"name":"dave","age":35}'
# [{"name":"dave","age":35}]
# HTTP 201
```

### Malformed JSON → 422

```sh
curl -X POST http://127.0.0.1:8000/users \
  -H 'Content-Type: application/json' \
  --data-binary '{not json}'
# {"detail":[{"loc":["body"],"msg":"JSON decode error","type":"json_invalid"}]}
# HTTP 422
```

### Wrong Content-Type → 422

```sh
curl -X POST http://127.0.0.1:8000/users \
  -H 'Content-Type: text/plain' \
  --data-binary '{"name":"x","age":5}'
# {"detail":[… "loc":["body"] … "type":"model_attributes_type" …]}
# HTTP 422
```

A JSON body without any `Content-Type` is refused too, because a browser sends such a request to another site without
asking first. `quackapi_serve(8000, strict_content_type := false)` reads it as JSON.

### Body field type error

```sh
curl -X POST http://127.0.0.1:8000/users \
  -H 'Content-Type: application/json' \
  --data-binary '{"name":"x","age":"nope"}'
# loc=["body","age"], type=type_error
# HTTP 422
```

### Query wins when both are present

If the same name is in the query string and the JSON body, the **query value wins**:

```sh
curl -X POST 'http://127.0.0.1:8000/users?name=fromq&age=9' \
  -H 'Content-Type: application/json' \
  --data-binary '{"name":"fromb","age":99}'
# [{"name":"fromq","age":9}]
```

### Flexible fields with VARIANT

Use a native VARIANT when a JSON field can contain different value kinds:

```sql
CREATE ROUTE inspect_payload POST '/inspect-payload'
  PARAM payload VARIANT AS
SELECT $payload AS payload, variant_typeof($payload) AS native_type;
```

An object or list stays structured; `"123"` remains a string and `123` remains a
number. Explicit JSON null is valid for an unconstrained VARIANT. A missing
required field still returns 422. A query, path, header, cookie or form value
arrives as a VARIANT string, so query precedence also changes its value kind.
`DEFAULT` literals keep their native SQL literal type. Numeric bounds require
numbers and length constraints require strings; DEFAULT NULL permits explicit
null even with those constraints.

Use `BODY TYPE` when fields need declared types alongside flexible leaves:

```sql
CREATE ROUTE typed_payload POST '/typed-payload'
  BODY TYPE '{"amount":"DECIMAL(24,4)","payload":"VARIANT"}' AS
SELECT $body.amount AS amount, $body.payload AS payload;
```

Each field is also there under its own name: `$amount` is the same `DECIMAL(24,4)` as `$body.amount`.

The amount binds directly to DECIMAL while only the flexible leaf uses VARIANT.
See [validation and nullability](../PYDANTIC_PARITY.md) for BODY SCHEMA
intersections and OpenAPI behavior. JSON responses still have JSON's limited
type vocabulary; use [typed Arrow/Parquet receipts](extension-composition.md#typed-arrow-and-parquet-replies)
when the caller needs the native result types.

---

## Raw body (`$body`)

When the handler references `$body`, the raw payload string is available:

```sql
CREATE ROUTE echo_body POST '/echo-body' AS
SELECT $body::VARCHAR AS body;
```

```sh
curl -X POST http://127.0.0.1:8000/echo-body \
  -H 'Content-Type: application/json' \
  --data-binary '{"k":1}'
# body field contains the raw JSON text
```

---

## Form urlencoded

`BODY TYPE` and `BODY SCHEMA` require JSON; form and multipart requests are rejected for those routes. Path captures and server-generated request IDs take precedence over form fields.

`Content-Type: application/x-www-form-urlencoded` binds form fields the same way:

```sql
CREATE ROUTE form_submit POST '/form-submit' AS
SELECT $name::VARCHAR AS name, $age::INTEGER AS age;
```

```sh
curl -X POST http://127.0.0.1:8000/form-submit \
  -H 'Content-Type: application/x-www-form-urlencoded' \
  --data-binary 'name=zed&age=31'
# [{"name":"zed","age":31}]
# HTTP 200
```

`+` and `%20` decode as spaces.

---

## Multipart file upload

Multipart fields and files bind by part name. File content is `$file` (or the part name). Filename helpers:

- `$file_filename` — filename for the part named `file`
- `$filename` — convenience alias used in common handlers

```sql
CREATE ROUTE upload POST '/upload' AS
SELECT $file::VARCHAR AS content, $file_filename::VARCHAR AS filename;
```

```sh
# multipart boundary=testbnd, part name=file, filename=test.txt, body=hello
curl -X POST http://127.0.0.1:8000/upload \
  -H 'Content-Type: multipart/form-data; boundary=testbnd' \
  --data-binary $'--testbnd\r\nContent-Disposition: form-data; name="file"; filename="test.txt"\r\n\r\nhello\r\n--testbnd--\r\n'
# [{"content":"hello","filename":"test.txt"}]
```

Fields + file:

```sql
CREATE ROUTE upload_fields POST '/upload-fields' AS
SELECT $title::VARCHAR AS title,
       $file::VARCHAR AS content,
       $filename::VARCHAR AS filename;
```

---

### Several files, their names and types

`PARAM <name> UPLOAD` is one file with everything known about it, and `UPLOAD[]` takes any number under one name:

```sql
CREATE TABLE photos (name VARCHAR, content_type VARCHAR, size BIGINT, content BLOB);

CREATE ROUTE add_photos POST '/photos' STATUS 201
  PARAM photos UPLOAD[] MIN_ITEMS 1 MAX_ITEMS 5
  AS
INSERT INTO photos SELECT p.filename, p.content_type, p.size, p.content FROM unnest($photos) t(p)
RETURNING name, size;
```

```sh
curl -X POST http://127.0.0.1:8000/photos -F photos=@cat.png -F photos=@dog.png
# [{"name":"cat.png","size":20481},{"name":"dog.png","size":18220}]
```

A file has `filename`, `content_type`, `size` and `content`, a `BLOB` with the exact bytes. The name and type are what
the client says, so do not trust them. `PARAM cover UPLOAD DEFAULT NULL` makes a file optional. `/docs` shows a file
picker for each.

---

## BODY SCHEMA (JSON Schema validation)

Add `BODY SCHEMA '<json-schema>'` to validate the JSON object **before** the handler runs. This uses DuckDB’s `json_schema` machinery under the hood. The `json_schema` extension is loaded when the route is created (and must be available from [Query.Farm's repository](install.md#extensions-that-quackapi-can-use)), so request handling never performs an installation.

```sql
CREATE ROUTE create_user POST '/users' STATUS 201
  BODY SCHEMA '{"type":"object","required":["name","age"],"properties":{"name":{"type":"string"},"age":{"type":"integer"}},"additionalProperties":false}'
  AS
SELECT $name::VARCHAR AS name, $age::INTEGER AS age;
```

```sh
curl -X POST http://127.0.0.1:8000/users \
  -H 'Content-Type: application/json' \
  --data-binary '{"name":"ada","age":42}'
# [{"name":"ada","age":42}]
# HTTP 201

curl -X POST http://127.0.0.1:8000/users \
  -H 'Content-Type: application/json' \
  --data-binary '{"name":"ada"}'
# HTTP 422 — loc includes body, type=value_error (required property 'age')
```

`BODY SCHEMA` can appear before or after `PARAM` clauses. Quote the schema as a SQL string (`''` to escape a single quote inside).

---

## Body size limit

Request bodies larger than **8 MiB** are rejected with **413** by default. A
route can set a smaller or larger limit with `WITH (max_request_bytes := ...)`;
the server's `max_request_bytes` serve option is the hard ceiling and defaults
to 8 MiB. Raising that ceiling does not change routes that omit the route option.

```sql
-- Allow image or other larger uploads on this route only. The server must
-- also be started with max_request_bytes at least this large.
CREATE ROUTE upload POST '/uploads'
  WITH (max_request_bytes := 12582912)
  AS SELECT length($body::VARCHAR) AS bytes;

SELECT * FROM quackapi_serve(
  8000,
  max_request_bytes := 16777216
);
```

Limits are bytes, must be positive, and a route limit above the serve ceiling
is capped by the serve ceiling. `quackapi_routes()` exposes the explicit
route limit in its `max_request_bytes` column; `NULL` means the default 8 MiB
route limit.

---

## Mutation pattern (INSERT … RETURNING)

Handlers are ordinary SQL. Mutations are `INSERT` / `UPDATE` / `DELETE` with `RETURNING`:

```sql
CREATE TABLE decisions (
  suggestion_id INTEGER,
  status VARCHAR,
  actor VARCHAR
);

CREATE ROUTE decide POST '/api/suggestions/:id/decision' STATUS 201
  PARAM status VARCHAR
  PARAM actor VARCHAR DEFAULT 'reviewer'
  AS
INSERT INTO decisions BY NAME
SELECT $id::INTEGER AS suggestion_id,
       $status AS status,
       $actor AS actor
RETURNING *;
```

```sh
curl -X POST http://127.0.0.1:8000/api/suggestions/1/decision \
  -H 'Content-Type: application/json' \
  -d '{"status":"accepted"}'
```

---

## Next

- [Headers, cookies, redirects, status codes](headers-cookies-redirects.md)  
- [Auth](auth.md)
