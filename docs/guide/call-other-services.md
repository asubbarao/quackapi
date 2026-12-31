# Calling other services

A handler can call another HTTP service: an LLM, a payment provider, a service of your own. The answer is a value or a
table, like everything else in SQL. Connections are kept, so the second call to a server is faster than the first.

```sql
CREATE ROUTE rate GET '/rates/:currency' AS
SELECT (body->>'rate')::DECIMAL(18, 6) AS rate
FROM quackapi_fetch('GET', 'http://127.0.0.1:9000/rates/' || url_encode($currency), timeout_ms := 2000);
```

| You want | Function |
|---|---|
| The whole answer, with any method | [`quackapi_fetch`](#any-method) |
| An answer while it is being written, such as an LLM's | [`quackapi_fetch_events`, `quackapi_fetch_lines`](#an-llms-answer-while-it-is-being-written) |
| A function per operation of a service that has an OpenAPI document | [`quackapi_openapi_macros`](#sql-functions-from-an-openapi-document) |
| To send a message that must arrive, even if the other side is down for an hour | [Webhooks](webhooks.md#sending) or a [queue](queue.md) |

## Any method

`quackapi_fetch(method, url, body, headers)` takes GET, HEAD, OPTIONS, POST, PUT, PATCH and DELETE. The last two
arguments can be left out.

```sql
CREATE ROUTE rename PATCH '/customers/:id' ENVELOPE object
  PARAM name VARCHAR
AS
SELECT CASE status
    WHEN 200 THEN body::JSON
    WHEN 404 THEN quackapi_error(404, 'No such customer')
    ELSE quackapi_error(502, 'The customer service answered ' || coalesce(status::VARCHAR, error))
  END AS customer
FROM quackapi_fetch('PATCH', 'http://127.0.0.1:9000/customers/' || url_encode($id),
  to_json({name: $name}),
  MAP {'Authorization': 'Bearer ' || getenv('CUSTOMERS_KEY')});
```

- **An answer such as 404 or 500 is not an error.** Check `status`. When there was no answer at all, `status` is `0`
  and `error` says why.
- **The body** is text, JSON or a BLOB. For an object write `to_json({…})`. Text and JSON are sent as
  `application/json` and a BLOB as `application/octet-stream`, unless you pass `content_type := '…'`.
- **A header that is NULL is not sent.** `getenv` reads the key from the environment, so it is not in your SQL. It is a
  function of the DuckDB shell.
- **A redirect is followed.** When it leads to another host, only headers that hold no secret go along, such as `Accept`,
  `Content-Type` and `Idempotency-Key`. Your keys stay with the server that you named.
- **Put values into an address with `url_encode`**, or a value with a `/` or a `?` in it asks for something else.
- In a `SELECT` for many rows, write `quackapi_fetch(…)` as a value: `SELECT id, quackapi_fetch('GET', url) AS answer
  FROM partners`. The calls of up to 2,048 rows run at the same time.

`quackapi_get(url)` and `quackapi_post(url, body)` are the same with fewer arguments. All options are in the
[reference](../reference/functions.md#quackapi_fetchmethod-url-body-headers-content_type).

## Try again when the other service is busy

```sql
CREATE ROUTE summary POST '/summary' ENVELOPE object
  PARAM request_key VARCHAR HEADER 'Idempotency-Key'
AS
SELECT CASE WHEN status = 200 THEN body ELSE quackapi_error(502, 'The other service is busy') END AS summary
FROM quackapi_fetch('POST', 'http://127.0.0.1:9000/summary', $body::VARCHAR,
  headers := MAP {'Idempotency-Key': $request_key}, retries := 3);
```

`retries := 3` sends the request up to four times. It tries again when the connection fails, and after a 429, 502, 503
or 504. Before each new try it waits: about half a second, then twice as long each time, and at least as long as the
other service asks for in `Retry-After`. It never waits past the time limit of the request; then you get the last
answer at once.

A POST or a PATCH that is sent twice may do its work twice, so `retries` is refused for them. Send an
`Idempotency-Key` header if the other service knows it, or say `retry_unsafe := true`.

## Keep to the other service's limits

A service that allows ten calls a second, or an LLM that runs four at a time, gets a
[lane](self-dispatch.md#lanes-how-much-at-once). All calls that name it share it, from every route and query:

```sql
CREATE LANE model WITH (at_once = 4, rate = '10/1s');

CREATE ROUTE titles POST '/titles' ENVELOPE object AS
SELECT CASE WHEN status = 200 THEN body ELSE quackapi_error(503, 'Try again later') END AS title
FROM quackapi_fetch('POST', 'http://127.0.0.1:9000/titles', $body::VARCHAR, lane := 'model');
```

`lane := 'model'` works for `quackapi_fetch`, `quackapi_get`, `quackapi_post`, `quackapi_fetch_events`,
`quackapi_fetch_lines` and [`quackapi_run`](run-programs.md). A call waits for its turn, at most until the time limit of the request. If its turn
does not come, it is not sent, and `error` says so. Waiting does not count as `timeout_ms`: in a lane, each try has all
of it. A stream keeps its turn until its last row has arrived.

In a lane, a refused call (429, or 503 with `Retry-After`) is sent again up to the lane's `retry_refused` times, 3 by
default and also for a POST, and `retries := n` in the call takes the place of that number and covers the other
failures too.

## How many calls at once

`SELECT quackapi_get(url) FROM …` makes one call for each row, many of them at a time. The answer is there when the
slowest has come back, not after the sum of all of them.

One query has at most 65 calls on the way, and the whole server 512 besides the ones that requests wait for themselves.
The rest wait their turn. Requests take turns too, so one with a thousand calls does not hold up one with a single call.
Waiting costs next to no CPU time.

A request keeps its worker until the answer is there. The server has 32, so with calls that take 20 ms it answers up to
1,600 requests per second. `quackapi_serve(8000, worker_threads := 128)` allows more at a time.

A service that allows fewer at a time answers 429; see [the section above](#try-again-when-the-other-service-is-busy).

## Addresses that come from users

A user who can choose the address can point it at a server that only yours can reach. `public_only := true` refuses
private, loopback and link-local addresses, also when a public name stands for one, and follows no redirects:

```sql
CREATE ROUTE preview POST '/preview' PARAM url VARCHAR AS
SELECT status, body[:500] AS start FROM quackapi_fetch('GET', $url, public_only := true, timeout_ms := 3000);
```

## An LLM's answer while it is being written

`quackapi_fetch_events` gives a row for each server-sent event of the answer, as soon as it arrives. In a route with
[`FORMAT sse`](stream.md) or `WITH (stream := true)` each row goes on to your client at once. What happens in between
is SQL: this route makes the prompt from a table, and sends only the text.

```sql
CREATE ROUTE ask POST '/ask' FORMAT sse
  PARAM question VARCHAR
AS
SELECT data->'choices'->0->'delta'->>'content' AS text
FROM quackapi_fetch_events('POST', 'http://127.0.0.1:9000/v1/chat/completions', (
  SELECT to_json({
    model: 'small',
    stream: true,
    messages: [{role: 'system', content: 'Answer from these notes: ' || string_agg(content, chr(10))},
               {role: 'user', content: $question}]
  }) FROM notes))
WHERE data <> '[DONE]';
```

```sh
curl -N http://127.0.0.1:8000/ask -H 'Content-Type: application/json' -d '{"question": "What do ducks say?"}'
# data: {"text":"Qu"}
#
# data: {"text":"ack"}
```

The columns are `data`, `event`, `id`, `status` and `error`. For services that answer in lines, such as Ollama,
`quackapi_fetch_lines` gives `line`, `status` and `error`.

**When it goes wrong.** An answer other than 2xx is one row with the whole body as `data` and its `status`. A
connection that fails, or breaks off in the middle, ends with a row that has an `error`. Turn both into an error of
your own:

```sql
SELECT CASE WHEN status = 200 AND error IS NULL THEN data
            ELSE quackapi_error(502, 'The model is not available') END AS data
FROM quackapi_fetch_events(…)
```

If that happens before the first row, your client gets the 502. Later the status is already sent, so the answer breaks
off, which a client can tell from a complete one.

**When the client leaves**, the call ends too, at the latest with the next row. The LLM then stops writing, if it
notices that nobody reads.

**Time.** `query_timeout_ms` counts for each wait and not for the whole answer. So does `timeout_ms`, the longest time
without anything from the other side.

**Many at once.** A stream whose arguments are plain values waits without a thread. One whose arguments come from a
table, as the prompt above, holds one of DuckDB's `threads` while it runs. With more of these than threads, rows arrive
in groups. `SET threads` to more than the streams you expect at a time.

Give the arguments as above, as a subquery in parentheses. Options such as `lane := 'model'` come after them. With
`FROM notes n, quackapi_fetch_events('POST', n.url)` there is one call for each row, but DuckDB joins them first, and your client gets everything at the end.

### Keep the answer

A window adds up the pieces while they pass. When the last event comes, the whole answer goes into a [queue](queue.md):

```sql
CREATE QUEUE answers;

CREATE ROUTE chat POST '/chat' FORMAT sse
  PARAM question VARCHAR
AS
WITH pieces AS (
  SELECT data, piece, string_agg(piece, '') OVER (ROWS UNBOUNDED PRECEDING) AS so_far
  FROM (SELECT data, TRY_CAST(data AS JSON)->'choices'->0->'delta'->>'content' AS piece
        FROM quackapi_fetch_events('POST', 'http://127.0.0.1:9000/v1/chat/completions',
          to_json({model: 'small', stream: true, messages: [{role: 'user', content: $question}]})))
)
SELECT piece AS text,
  CASE WHEN data = '[DONE]' THEN quackapi_enqueue('answers', to_json({question: $question, answer: so_far})::VARCHAR)
  END AS answer_id
FROM pieces;

CREATE ROUTE answers GET '/answers' AS
SELECT id, payload->>'question' AS question, payload->>'answer' AS answer
FROM quackapi_jobs WHERE queue = 'answers' ORDER BY id;
```

```sh
curl -N http://127.0.0.1:8000/chat -H 'Content-Type: application/json' -d '{"question": "What do ducks say?"}'
# data: {"text":"Qu","answer_id":null}
#
# data: {"text":"ack","answer_id":null}
#
# data: {"text":null,"answer_id":1}
curl http://127.0.0.1:8000/answers
# [{"id":1,"question":"What do ducks say?","answer":"Quack"}]
```

`TRY_CAST` is there because `[DONE]` is not JSON. An answer whose client left halfway is not kept. Don't use
`WITH … AS MATERIALIZED` or `ORDER BY` here: they wait for the last row, and so does your client.

### Services that need https

`quackapi_fetch_events` and `quackapi_fetch_lines` read `http://` only, and say so for `https://`. DuckDB's own HTTP
client, which quackapi uses for `https://`, gives an answer only when it is complete. A small proxy on the same machine
adds the `https`. With [Caddy](https://caddyserver.com/) that is one command, and `http://127.0.0.1:9000` is then the
provider's address:

```sh
caddy reverse-proxy --from http://127.0.0.1:9000 --to https://api.openai.com --change-host-header
```

Without a proxy, `curl` can do it. [`quackapi_run_lines`](run-programs.md) gives its output line by line, and what
starts with `data: ` is an event:

```sql
SET GLOBAL quackapi_run_programs = ['curl'];

CREATE ROUTE ask_openai POST '/ask-openai' FORMAT sse
  PARAM question VARCHAR
AS
SELECT CASE WHEN stream = 'exit' THEN quackapi_error(502, 'The model is not available')
            ELSE TRY_CAST(text[7:] AS JSON)->'choices'->0->'delta'->>'content' END AS text
FROM quackapi_run_lines(
  ['curl', '-N', '-sS', '--fail-with-body', '-H', 'Content-Type: application/json', '-H', '@/etc/app/openai.header',
   '--data-binary', '@-', 'https://api.openai.com/v1/chat/completions'],
  stdin := to_json({model: 'gpt-4.1-mini', stream: true, messages: [{role: 'user', content: $question}]})::VARCHAR,
  lane := 'model')
WHERE (stream = 'stdout' AND text LIKE 'data: {%') OR (stream = 'exit' AND exit_code IS DISTINCT FROM 0);
```

```sh
curl -N http://127.0.0.1:8000/ask-openai -H 'Content-Type: application/json' -d '{"question": "What do ducks say?"}'
# data: {"text":"Qu"}
#
# data: {"text":"ack"}
```

- **The key** is in the file `/etc/app/openai.header`, as the line `Authorization: Bearer sk-…`. In the arguments, every
  user of the machine could read it with `ps`.
- **There is no `status` column.** With `--fail-with-body` the exit code is 22 for a status of 400 or more.
- **Only a lane's limits count here**, not its `retry_refused`, because Quackapi does not see the answer's status.
- **The arguments are plain values.** A prompt that comes from a table needs the proxy.
- **Never make the address from a request.** `curl` has no `public_only`, and it can also read and write files. Don't
  allow it where callers [send their own SQL](sql-over-http.md).

`quackapi_fetch` does take `https://`, once `httpfs` or [`curl_httpfs`](../curl_httpfs.md) is loaded. It cannot send
PATCH there, nor a body with DELETE. Those too go through the proxy.

## SQL functions from an OpenAPI document

Many services publish an [OpenAPI](https://www.openapis.org/) document of what they can do. `quackapi_openapi_macros`
turns it into SQL functions, one for each operation:

```sql
SELECT r.status, r.body
FROM (SELECT quackapi_selfdispatch('CREATE SCHEMA IF NOT EXISTS shop; ' || string_agg(statement, '; ')) AS r
      FROM quackapi_openapi_macros((SELECT content FROM read_text('shop.json')), 'shop'));
```

`string_agg` makes it one script, whose statements run one after another. The `status` is 200. When a statement failed
it is 422, and `body` says why. Then:

```sql
SELECT (shop.get_order(1001)).body->>'customer';

CREATE ROUTE order_for GET '/shipping/:id' ENVELOPE object AS
SELECT CASE WHEN status = 200 THEN body::JSON ELSE quackapi_error(502, 'The shop is closed') END AS "order"
FROM (SELECT unnest(r) FROM (SELECT shop.get_order($id, retries := 2) AS r));
```

The functions are ordinary macros and stay in your database file. Run the first statement again when the document
changes. To see them without making them, look at the rows: `name`, `method`, `path`, `summary`, `note` and
`statement`. With a `WHERE` you take only some, such as `WHERE name LIKE 'repos%'`: the more than 1,000 of GitHub take
a few seconds to make.

- **Arguments** have the names of the document, with `_` for other signs than letters and digits. What the operation
  needs comes first, in the order of the path. The rest is given by name and is left out of the call when it is NULL.
  A field of the JSON body is an argument too. A body that has no fixed fields is one argument, `body`.
- **Values** are sent as they are, whatever is in them. A NULL in the path means no call, and the result is NULL.
- **The result** is the same as from `quackapi_fetch`: `status`, `body`, `headers`, `error` and so on.
- **Every function** also takes `base_url`, `timeout_ms` and `retries`, and `auth` if the operation asks for a sign-in.

**The key.** Pass `auth := …` in each call, or say once where it comes from. That is SQL, which runs at each call, so the
key itself is not in the macros:

```sql
FROM quackapi_openapi_macros((SELECT content FROM read_text('shop.json')), 'shop',
  'https://test.shop.example/v1', 'getenv(''SHOP_KEY'')');
```

The third argument replaces the document's server address, and is needed when that has no host, as in quackapi's own
`/openapi.json`. How the key is sent is up to the document: as a bearer token, in a header, in the query or in a cookie.
For `basic` it is `user:password`. A document that does not mention sign-in gets a bearer token. The key goes to the
server that the document names, so use documents you trust, or give the address.

**A schema of its own.** The document chooses the names of the functions. So `main` and other schemas on your search path
are refused: an operation named `getenv` there would get your variables in place of DuckDB's own function.

**What is left out** stands in `note`: objects in a query or a form, and cookies. An operation that needs one of these, or a
`multipart` body, has no `statement`. The document must be OpenAPI 3.0 or 3.1 as JSON. Over `https://`, `PATCH`
[needs a proxy](#services-that-need-https).
