# quackapi

**Write a web API in SQL.** quackapi is an extension for [DuckDB](https://duckdb.org), a database that runs
inside a single process. You describe each endpoint as one SQL query. quackapi checks the request, runs the
query and returns JSON. There is no separate web server or application code to run.

If you know [FastAPI](https://fastapi.tiangolo.com): this is the same idea with SQL instead of Python. It returns
the same validation errors and has the same `/docs` page.

[![Every benchmark test as a column standing in water. The water is FastAPI's speed: 135 of 147 columns stand clear of it and 5 are under it.](bench/site/card.jpg)](bench/RESULTS.md)

*Each column is one test, and the water level is FastAPI's speed. [How it was measured, and every number](bench/RESULTS.md).*

## Quickstart

You need [DuckDB 2.0](https://duckdb.org/install). Start it with `duckdb`, then enter:

```sql
INSTALL quackapi FROM community;
LOAD quackapi;

CREATE ROUTE hello GET '/hello' AS SELECT 'world' AS msg;
CREATE ROUTE item GET '/items/:id' AS SELECT $id::INTEGER AS id, $id::INTEGER * 2 AS doubled;

FROM quackapi_serve(8000);
```

The server is now running, and the DuckDB prompt is still yours to use. From another terminal:

```sh
curl http://127.0.0.1:8000/hello
# [{"msg":"world"}]

curl http://127.0.0.1:8000/items/21
# [{"id":21,"doubled":42}]

curl http://127.0.0.1:8000/items/abc
# {"detail":[{"loc":["path","id"],"msg":"Input should be a valid integer, unable to parse string as an integer","type":"int_parsing"}]}
```

The last request is refused with status 422, because `$id::INTEGER` says that `id` is a whole number.
Open <http://127.0.0.1:8000/docs> to see and try your endpoints in the browser.

Run `LOAD quackapi;` before the first `CREATE ROUTE`, as its own statement. `duckdb -c "LOAD …; CREATE ROUTE …"`
fails, because DuckDB reads the whole text before it loads the extension.

## A complete example

[`examples/orders`](examples/orders/README.md) is a small orders API in one SQL file: a table, a list with paging,
totals per region, and an endpoint that adds an order, checks every field and needs an API key. It starts with
one command:

```sh
duckdb orders.duckdb -f examples/orders/app.sql
```

While you write your own, add `reload := 'app.sql'` to its `quackapi_serve` line, and the server
[follows the file](docs/guide/reload.md) each time you save it.

This is its endpoint for adding an order:

```sql
CREATE ROUTE add_order POST '/orders' STATUS 201 REQUIRE staff ENVELOPE object
  PARAM region VARCHAR MIN_LENGTH 1 MAX_LENGTH 32
  PARAM customer VARCHAR MIN_LENGTH 1 MAX_LENGTH 64
  PARAM amount DOUBLE GE 0
  PARAM quantity INTEGER GE 1 LE 1000
AS
INSERT INTO orders BY NAME
SELECT nextval('order_ids')::INTEGER AS id, $region AS region, $customer AS customer,
       $amount AS amount, $quantity AS quantity
RETURNING *;
```

The [Docker image](docs/guide/docker.md) runs a file like this too.

Three larger apps, each tested on every change:

- [`examples/shop`](examples/shop/README.md): an online shop API with accounts, carts, coupons, checkout and an admin side.
- [`examples/chat`](examples/chat/README.md): a team chat with web pages, private channels and live updates.
- [`examples/from-fastapi`](examples/from-fastapi/README.md): a FastAPI blogging API, and the same API in SQL next to it.
- [`examples/agent-replay`](examples/agent-replay/README.md): which past calls of AI agents would break after a change of your routes.
- [`examples/browser-timing`](examples/browser-timing/README.md): how much of a page's wait is SQL, and how much is the network.

## What it can do

| You want | You write | Guide |
|---|---|---|
| An endpoint | `CREATE ROUTE … AS SELECT …` | [Routes](docs/guide/routes-and-params.md) |
| A whole API from one table | `CREATE API FOR TABLE … WRITABLE` | [Table API](docs/guide/table-api.md) |
| Checked input, with defaults and limits | `PARAM n INTEGER DEFAULT 20 LE 100` | [Parameters](docs/guide/routes-and-params.md), [request bodies](docs/guide/request-bodies.md) |
| Sign-in by API key or JWT | `CREATE AUTH …`, then `REQUIRE …` on a route | [Auth](docs/guide/auth.md) |
| Rows each caller may see | `CREATE ROW ACCESS POLICY …` | [Policies](docs/guide/policies.md) |
| Endpoints that share a prefix and sign-in | `CREATE GROUP …` | [Groups](docs/guide/groups.md) |
| Its own errors, status and headers | `quackapi_error(404, 'No such order')`, a column named `response_status` | [Errors](docs/guide/headers-cookies-redirects.md#errors-from-a-handler) |
| HTML, CSV, Parquet, Arrow or files | a column named `html`, or `FORMAT …` | [Response formats](docs/guide/response-formats.md) |
| Live updates | `CREATE STREAM …` | [Streams and WebSockets](docs/guide/stream.md) |
| Slow work in the background | `ASYNC` on a route, or `CREATE QUEUE …` | [Background jobs](docs/guide/background-jobs.md), [queues](docs/guide/queue.md) |
| Running a program, with its output live | `quackapi_run`, `quackapi_run_lines` | [Running programs](docs/guide/run-programs.md) |
| Webhooks in and out, signed | `CREATE AUTH … AS HMAC`, `CREATE WEBHOOK …` | [Webhooks](docs/guide/webhooks.md) |
| Data from Postgres | `ATTACH … (TYPE postgres)` | [Postgres](docs/guide/postgres.md) |
| An OpenAPI description | nothing, it is built in | [OpenAPI](docs/guide/openapi.md) |

Anything else DuckDB can do in a query, an endpoint can do too: read Parquet or CSV files, join them with your
tables, or call functions from [other extensions](docs/guide/extension-composition.md).

## Speed

<!-- Speed results go here: one table, copied from a saved run of the benchmark, naming the run and the machine. -->

There is no published comparison yet. One with FastAPI, with the same endpoints and the same data on both sides, is
in progress. [`bench/`](bench/README.md) says what may be published here and when. To get the most out of a server,
see [running the server fast](docs/guide/performance.md).

## When not to use it

- **Many writers at once.** DuckDB lets one process write to a database file. That suits reads, reports and light
  writing, not a busy checkout.
- **Logic that isn't SQL.** An endpoint is a query. If yours needs Python libraries or long procedural code, use
  FastAPI. [Which FastAPI features exist here](docs/fastapi-parity.md) lists what carries over.
- **Sign-in with SAML.** [Sign-in through Google, Okta, Auth0, Cognito](docs/guide/auth.md) and other OpenID Connect
  providers works; SAML does not.
- **A finished, stable product.** quackapi is experimental. The [changelog](CHANGELOG.md) lists what changed.

Endpoints live in memory unless you save them. `FROM quackapi_save()` keeps them in the database file, next to your
tables, and `quackapi_serve(8000, restore := true)` brings them back. See
[keep your API after a restart](docs/guide/after-a-restart.md).

## Security

- The server listens on `127.0.0.1`, so only your own machine can reach it. `host := '0.0.0.0'` opens it to the
  network. Anything an endpoint's SQL can read, its callers can read, so put `REQUIRE` on every endpoint first.
- quackapi does not serve HTTPS itself. Put Caddy or nginx in front: [HTTPS](docs/guide/https.md) has both setups.
- WebSocket and event streams are public until you give them `REQUIRE` too.

## Documentation

- [Guide and reference](docs/index.md)
- [What is built and what is not](docs/FEATURE_STATUS.md)
- [Roadmap](docs/ROADMAP.md): what is planned, and what was turned down and why
- [Compared with FastAPI](docs/fastapi-parity.md), by running both
- [Install without the community repository, or build from source](docs/guide/install.md)
- [Changelog](CHANGELOG.md), and [how to upgrade to 0.2.0](docs/MIGRATION.md)

## Working on quackapi

```sh
git clone --recurse-submodules https://github.com/asubbarao/quackapi
cd quackapi
GEN=ninja make release        # builds DuckDB too, so the first build is slow
./build/release/duckdb        # a DuckDB shell with quackapi inside; run LOAD quackapi;
```

[`test/README.md`](test/README.md) explains the tests. quackapi was inspired by
[httpserver](https://github.com/Query-farm/httpserver), PostgREST and Datasette.

## License

MIT, Copyright (c) 2026 Alok Subbarao
