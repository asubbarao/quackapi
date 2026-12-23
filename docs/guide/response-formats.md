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
| single column `html` | `text/html; charset=utf-8` (raw string body) |
| single column `text` | `text/plain; charset=utf-8` |
| `location` | `Location` header (use with `STATUS 3xx` for redirects) |
| `set_cookie` / `set-cookie` | `Set-Cookie` header (stripped from JSON body) |

## Promise the columns of an answer

`RETURNS` names the columns and types that a route answers. `CREATE ROUTE` fails when the handler does something else:

```sql
CREATE TABLE people (id INTEGER, name VARCHAR);

CREATE ROUTE person GET '/people/:id' RETURNS (id INTEGER, name VARCHAR) ENVELOPE object EMPTY STATUS 404 AS
SELECT * FROM people WHERE id = $id;
```

If someone adds a `password` column to `people` later, this route answers 500 instead of sending it. Without `RETURNS`,
`SELECT *` would. The API description uses the declaration, and columns that shape the answer, such as `set_cookie`,
are not part of it.

## Large CSV and NDJSON answers, sent as they are made

An answer is built in memory first and may not pass `max_response_bytes` (16 MiB). `WITH (stream := true)` sends CSV
or NDJSON while the query runs, so an answer can have any size and its first rows arrive at once:

```sql
CREATE ROUTE export GET '/export.csv' FORMAT csv WITH (stream := true) AS
SELECT i AS id, 'Book ' || i AS title FROM range(10000000) t(i);
```

- An error before the first row still answers with its own status. After that the connection breaks off without
  the closing chunk, so a client sees an incomplete answer, not a short one.
- `query_timeout_ms` limits the wait for each piece, not the whole answer.
- The answer is not compressed, and `AFTER` middleware can add headers but does not see the body.
- Each one counts toward [`max_streams`](running-a-server.md#how-many-requests-at-once).

## Parquet file responses

`FORMAT PARQUET` returns a complete Parquet file body with content type
`application/vnd.apache.parquet`:

```sql
CREATE ROUTE export GET '/export.parquet' FORMAT PARQUET AS
SELECT 42::BIGINT AS id, 'verified' AS label;
```

Save the HTTP body directly as a `.parquet` file and open it with `read_parquet`.
The URL suffix is optional; `FORMAT PARQUET` selects the encoding. A browser
attachment filename is configured separately through `Content-Disposition`.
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

A route can return an Arrow IPC stream, including `BLOB` values as binary data:

```sql
CREATE ROUTE image_rows GET '/images' FORMAT ARROW AS
  SELECT image_bytes AS png FROM generated_images;
```

Alternatively, send `Accept: application/vnd.apache.arrow.stream` to a JSON-format
route. The response is an Arrow stream, not a raw PNG: an Arrow client must decode
it to obtain the bytes. `FORMAT ARROW` passes native DuckDB result batches to the
vendored nanoarrow encoder without rebuilding rows. The HTTP body is still
buffered, and the response cap is checked after each encoded batch. JSON rows
are encoded once while fetching results. Run [the large-response benchmark](../../bench/large_response.sql)
with this checkout's CLI to measure both paths. See
[reference/ddl.md](../reference/ddl.md) for negotiation and precedence.
For a direct PNG response, use `FORMAT binary` and return one row with a BLOB
named `body` and an optional `content_type`. DuckDB 2.0's `read_blob` reads a
file as a `BLOB`, including remote files supported by the active filesystem:

```sql
CREATE ROUTE image GET '/image/:id' FORMAT binary AS
  SELECT content AS body, 'image/png' AS content_type
  FROM read_blob('/srv/images/' || $id::VARCHAR || '.png');
```

The response body is the exact BLOB bytes. Omitting `content_type` uses
`application/octet-stream`; binary responses require exactly one row.
To pass on a file from another service, `read_blob(url)` is enough when you need only the bytes. When you also need
the status or headers, use [`quackapi_get`](../curl_httpfs.md), whose `body_blob` holds the exact bytes.
