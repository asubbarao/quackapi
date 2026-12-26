# Request bodies

Path, query, header, cookie, and body fields all bind into the same **`$name`** namespace. You do not declare a separate “body model class” — you use `$name` in SQL (and optionally a JSON Schema).

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## JSON body

Fields of a JSON object become parameters when the client sends `Content-Type: application/json`, on `POST`, `PUT`,
`PATCH` and `DELETE`.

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
# loc=["body","age"], type=int_parsing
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

Fields that `BODY TYPE` or the `properties` of `BODY SCHEMA` describe, also inside `allOf` or a `$ref`, are different: they come from the checked body
alone, under exactly that name, and so does `$body`. The query cannot replace them.
Behind an [`HMAC` scheme](webhooks.md) every field of the signed body wins over the query.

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
A body that doesn't fit is a 422 naming the first part that is wrong, such as
`"loc":["body","moves",1,"stock_id"]` for the second element of `moves`.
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

A route that reads only `$body` (no other field from the body) also takes a text body of its own type whole:
`application/sdp`, as WebRTC's WHIP sends an offer, `application/xml`, `application/yaml`, and `text/` types such as
`text/csv`. `text/plain` is refused like a body with no type, because a page of another site can send it without
asking first, and so is a body that is not UTF-8.

```sql
CREATE ROUTE whip POST '/whip' STATUS 201 FORMAT binary AS
SELECT encode(my_answer($body)) AS body, 'application/sdp' AS content_type,
       MAP {'Location': '/whip/1'} AS response_headers;
```

A request without a body is a 422 at `["body"]`. `$body` can stand beside a `PARAM` for each field, and
`WITH (extra := 'forbid')` then refuses the fields that have none.

`PARAM body VARCHAR` is something else: it is the field `body` of a JSON object or a form, and `$body` is then its value.

---

## Arrow: many rows at once

`BODY ARROW` takes an [Arrow](https://arrow.apache.org) IPC stream or file, and `quackapi_body()` is its rows. It is
the quick way to insert many rows, because nothing is turned into text and back.

```sql
CREATE TABLE readings (sensor INTEGER, measured_at TIMESTAMP, value DOUBLE);

CREATE ROUTE add_readings POST '/readings' STATUS 201
  BODY ARROW (sensor INTEGER, measured_at TIMESTAMP, value DOUBLE)
  WITH (max_request_bytes := 104857600) AS
INSERT INTO readings SELECT * FROM quackapi_body();
```

```python
import http.client, io
import pyarrow as pa

def send(table):
    body = io.BytesIO()
    with pa.ipc.new_stream(body, table.schema) as writer:
        writer.write_table(table)
    connection = http.client.HTTPConnection("127.0.0.1", 8000)
    connection.request("POST", "/readings", body.getvalue(),
                       {"Content-Type": "application/vnd.apache.arrow.stream"})
    return connection.getresponse().status

# From pandas: pa.Table.from_pandas(frame). From Polars: frame.write_ipc_stream(body).
# In JavaScript, with apache-arrow: tableToIPC(table, "stream").
```

- **The columns are the contract.** Each one is looked up by name and converted to its type; other columns are left
  out. A missing column, or a value that does not convert, is a 422. A user-defined type such as an `ENUM` works.
- A handler of [several statements](routes-and-params.md#several-statements-in-one-route) can use it, with the list of
  columns.
- **Without a list**, `BODY ARROW` gives the handler whatever columns the client sent. The handler is then checked only
  when a request comes.
- **All or nothing.** The rows are one statement, so a bad row undoes the insert.
- **Limits.** The [body size limit](#body-size-limit) counts the bytes sent, and again the bytes after decompression
  (ZSTD and LZ4 both work).
- **Encodings.** Dictionary and run-end encoded columns of simple values work, also inside structs. Encoded values in
  lists, and encoded lists or structs, are a 422, as are more than 4,096 columns and nested fields.
- `$name` parameters come from the path, query, headers and login as always. Authentication and rate limits come before
  the body is read as Arrow, and a [row policy](policies.md) covers what the handler reads.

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

`+` and `%20` decode as spaces. A browser sends a blank input as an empty value. For a `PARAM` with a `DEFAULT` that is
not text, such as `PARAM age INTEGER DEFAULT NULL`, that means the default.

---

## Multipart file upload

Multipart fields and files bind by part name. File content is `$file` (or the part name). Filename helpers:

- `$file_filename` — filename for the part named `file`
- `$filename` — convenience alias used in common handlers

When several fields or files have one name, the last one counts. [`UPLOAD[]`](#several-files-their-names-and-types) takes
them all.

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
the client says, so do not trust them. `PARAM cover UPLOAD DEFAULT NULL` makes a file optional. A text value among the files of an
`UPLOAD[]` is a 422. `/docs` shows a file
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
# {"detail":[{"loc":["body","age"],"msg":"Field required","type":"missing"}]}
# HTTP 422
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

Handlers are ordinary SQL. Mutations are `INSERT` / `UPDATE` / `DELETE` with `RETURNING`. The exception is an `UPDATE` of a
table that [another one refers to](routes-and-params.md#when-requests-write-at-the-same-time).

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

### Change only the fields that were sent

In a `PATCH`, a field that is left out keeps its value, and `null` empties it. Both arrive as `NULL`, so ask the JSON
body which one it was:

```sql
CREATE TABLE people (id INTEGER PRIMARY KEY, name VARCHAR NOT NULL, phone VARCHAR);
INSERT INTO people VALUES (1, 'ann', '555-0100');

CREATE ROUTE patch_person PATCH '/people/:id' ENVELOPE object EMPTY STATUS 404
  PARAM name VARCHAR DEFAULT NULL MIN_LENGTH 1
  PARAM phone VARCHAR DEFAULT NULL
AS
UPDATE people SET
  name  = CASE WHEN json_exists($body, '$.name')  THEN $name  ELSE name  END,
  phone = CASE WHEN json_exists($body, '$.phone') THEN $phone ELSE phone END
WHERE id = $id::INTEGER
RETURNING *;
```

```sh
curl -X PATCH http://127.0.0.1:8000/people/1 -H 'Content-Type: application/json' -d '{"phone": null}'
# {"id":1,"name":"ann","phone":null}
```

`{"name": null}` is a 422 here, because the column is `NOT NULL`. A
[table API](table-api.md) with `WRITABLE` does all this by itself.

---

## Next

- [Headers, cookies, redirects, status codes](headers-cookies-redirects.md)  
- [Auth](auth.md)
