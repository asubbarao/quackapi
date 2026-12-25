# Response formats

## Response modes (column names)

| Route mode or column | Response |
|-------------|----------|
| *(default)* | JSON **array of row objects** — types follow DuckDB column types |
| `ENVELOPE object` | One JSON object instead of a list. No row gives `null`, or the status in `EMPTY STATUS 404` |
| `FORMAT CSV`, `FORMAT NDJSON`, or that type in `Accept` | CSV, or one JSON object per line |
| `FORMAT SSE` | [Server-sent events](stream.md#events-from-a-route), one per row, from any method |
| `FORMAT PARQUET` | A complete Parquet file |
| `FORMAT ARROW` or Arrow `Accept` | Arrow IPC stream; `BLOB` columns are byte arrays in Arrow, not a raw file response |
| `FORMAT binary` | Exact `BLOB` response body from one row (`body` plus optional `content_type`) |
| single column `html` | `text/html; charset=utf-8`, sent as it is: [escape what goes into it](html-pages.md) |
| single column `text` | `text/plain; charset=utf-8` |
| `response_status`, `response_headers` | The [status and more headers](headers-cookies-redirects.md#status-codes), decided by the handler |
| `location` | `Location` header (use with `STATUS 3xx` for redirects) |
| `set_cookie` / `set-cookie` | `Set-Cookie` header (stripped from JSON body) |

When a client lists several formats in `Accept`, the one with the highest `q` wins, then the first. Answers whose format
`Accept` can change say `Vary: Accept`, so a cache keeps them apart.

## Promise the columns of an answer

`RETURNS` names the columns and types that a route answers. `CREATE ROUTE` fails when the handler does something else:

```sql
CREATE TABLE people (id INTEGER, name VARCHAR);

CREATE ROUTE person GET '/people/:id' RETURNS (id INTEGER, name VARCHAR) ENVELOPE object EMPTY STATUS 404 AS
SELECT * FROM people WHERE id = $id;
```

If someone adds a `password` column to `people` later, or changes the type of `name`, this route answers 500 instead of
sending it. Without `RETURNS`,
`SELECT *` would. The API description uses the declaration, and columns that shape the answer, such as `set_cookie`,
are not part of it.

Any column can be NULL, so the API description says `"type": ["integer", "null"]`. Write `RETURNS (id INTEGER NOT NULL, …)`
for a column that never is: clients made from the description then need no check for it, and a NULL there is a 500.

## Large answers, sent as they are made

An answer is built in memory first and may not pass `max_response_bytes` (16 MiB). `WITH (stream := true)` sends
`FORMAT json`, `csv`, `ndjson` or `arrow` while the query runs, so an answer can have any size and its first rows arrive at
once:

```sql
CREATE ROUTE export GET '/export.csv' FORMAT csv WITH (stream := true) AS
SELECT i AS id, 'Book ' || i AS title FROM range(10000000) t(i);
```

- An error before the first row still answers with its own status. After that the connection breaks off without
  the closing chunk, so a client sees an incomplete answer, not a short one.
- `query_timeout_ms` limits the wait for each piece, not the whole answer.
- It is [compressed](compression.md) piece by piece. `AFTER` middleware can add headers but does not see the body.
- `json` is one array, the same as without `stream`. It does not work with `ENVELOPE object`, `CACHE`, `parquet` or `binary`.
- Each one counts toward [`max_streams`](running-a-server.md#how-many-requests-at-once).

## Parquet file responses

`FORMAT PARQUET` returns a complete Parquet file body with content type
`application/vnd.apache.parquet`:

```sql
CREATE ROUTE export GET '/export.parquet' FORMAT PARQUET AS
SELECT 42::BIGINT AS id, 'verified' AS label;
```

Save the HTTP body directly as a `.parquet` file and open it with `read_parquet`.
The URL suffix is optional; `FORMAT PARQUET` selects the encoding. To name the
file that a browser saves, see [a file under its own name](#a-file-under-its-own-name).
DuckDB 2.0's native query submission and completion APIs write the Parquet file
from the already executed result chunks. QuackAPI retains the completed file
body before sending it; this is not progressive HTTP delivery.

For SQL callers, decode a binary reply directly into a typed receipt:

```sql
SELECT receipt.rows[1].id AS id, receipt.columns
FROM (SELECT quackapi_post('http://127.0.0.1:8000/sql',
                          '{"sql":"SELECT 42::BIGINT AS id"}',
                          response_format := 'parquet') AS receipt);
```

Use `response_format := 'arrow'` for Arrow IPC instead. Both forms consume the
binary HTTP body directly; no curl pipe or JSON reparsing is needed.

## Arrow responses and binary data

[Arrow](https://arrow.apache.org) keeps the types of the columns, and a client reads it without parsing text. Any
JSON route answers in Arrow when the client sends `Accept: application/vnd.apache.arrow.stream`; `FORMAT arrow` always
does.

```sql
CREATE ROUTE trades GET '/trades' FORMAT arrow WITH (stream := true) AS
SELECT i AS id, 'AAPL' AS symbol, (i % 100)::DECIMAL(10, 2) AS price FROM range(1000000) t(i);
```

| Client | Reads it with |
|--------|---------------|
| pyarrow | `pyarrow.ipc.open_stream(response).read_all()`, or batch by batch: `for batch in pyarrow.ipc.open_stream(response)` |
| pandas | `pyarrow.ipc.open_stream(response).read_pandas()` |
| Polars | `polars.read_ipc_stream(response)` |
| JavaScript (`apache-arrow`) | `await tableFromIPC(fetch(url))`, or batch by batch: `RecordBatchReader.from(await fetch(url))` |

- Rows go out in batches of about 1 MiB.
- `ENUM` and `UUID` arrive as text and `HUGEINT` as `DECIMAL(38, 0)`. `TIME WITH TIME ZONE` loses its offset.
- The batches are not compressed. An answer without `stream` is compressed as a whole when the client accepts it.

To send Arrow to a route, see [Arrow request bodies](request-bodies.md#arrow-many-rows-at-once). `BLOB` columns are
binary data inside the Arrow answer, not a raw file. [reference/ddl.md](../reference/ddl.md) has the rules for `Accept`.
For a direct PNG response, use `FORMAT binary` and return one row with a BLOB
named `body` and an optional `content_type`. DuckDB 2.0's `read_blob` reads a
file as a `BLOB`, including remote files supported by the active filesystem:

```sql
CREATE ROUTE image GET '/image/:id' FORMAT binary
  PARAM id VARCHAR PATTERN '^[A-Za-z0-9_-]+$' AS
  SELECT content AS body, 'image/png' AS content_type
  FROM read_blob('/srv/images/' || $id || '.png');
```

Keep the `PATTERN` when a request value is part of a file name. Without it, `*` finds files whose name the caller does
not know, and in a query value or a `{name:path}`, `../` leads out of the folder. [`CREATE STATIC`](static-files.md)
serves a whole folder and has this check built in.

The response body is the exact BLOB bytes. Omitting `content_type` uses
`application/octet-stream`; binary responses require exactly one row.

A `GET` that asks for a part with `Range` gets that part as a 206, so downloads resume and videos seek. The handler still
runs and makes the whole body. `If-Range` is compared with the `ETag` or `Last-Modified` that the handler sets in
`response_headers`. To cut the parts yourself, answer 206 with your own `Content-Range` and set `Accept-Ranges`; an
answer with another status than 200, or with its own `Accept-Ranges`, is sent as it is. Other formats ignore `Range`.

### A file under its own name

A column `response_headers` can say what the browser calls the file it saves. This serves uploads that are kept in a
table:

```sql
CREATE TABLE files (id INTEGER PRIMARY KEY, name VARCHAR, content_type VARCHAR, content BLOB);

CREATE ROUTE download GET '/files/:id' FORMAT binary EMPTY STATUS 404 AS
SELECT content AS body, content_type,
       {'Content-Disposition': 'attachment; filename*=UTF-8''''' || url_encode(name),
        'X-Content-Type-Options': 'nosniff'} AS response_headers
FROM files WHERE id = $id::INTEGER;
```

```sh
curl -i http://127.0.0.1:8000/files/1
# Content-Type: application/pdf
# Content-Disposition: attachment; filename*=UTF-8''R%C3%A9sum%C3%A9%202.pdf
```

`url_encode` keeps names with accents, spaces and quotes whole. With `inline` in place of `attachment` the browser shows
the file, which is safe only for types that you choose: a stranger's HTML would run as a page of your site.

### A file from another service

To pass on a file from another service, `read_blob(url)` is enough when you need only the bytes. When you also need
the status or headers, use [`quackapi_get`](../curl_httpfs.md), whose `body_blob` holds the exact bytes.
