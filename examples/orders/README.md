# Example: an orders API

One SQL file, [`app.sql`](app.sql), is the whole application: a table, five endpoints and an API key.

From the top folder of this repository, with [DuckDB 2.0](https://duckdb.org/install):

```sh
duckdb -c "INSTALL quackapi FROM community"     # once
duckdb orders.duckdb -f examples/orders/app.sql
```

It prints its address, `http://127.0.0.1:8000`, then one log line per request, and runs until you press Ctrl-C.
The first start creates 1,000 orders in `orders.duckdb`. Orders you add are kept there for the next start.

## Try it

One order:

```sh
curl http://127.0.0.1:8000/orders/7
# {"id":7,"region":"west","customer":"customer-19","amount":419.53,"quantity":20}
```

A page of orders, starting after order 998:

```sh
curl 'http://127.0.0.1:8000/orders?after=998&n=2'
# [{"id":999,"region":"east","customer":"customer-46","amount":436.52,"quantity":3},{"id":1000,"region":"west","customer":"customer-13","amount":391.45,"quantity":12}]
```

Totals per region, for orders of at least 10 items:

```sh
curl 'http://127.0.0.1:8000/stats?min_quantity=10'
# [{"region":"east","orders":159,"quantity":2461,"largest":999.68},{"region":"north","orders":84,"quantity":1272,"largest":973.9},{"region":"south","orders":150,"quantity":2064,"largest":985.79},{"region":"west","orders":150,"quantity":2300,"largest":992.77}]
```

Add an order. This needs the API key, which is `demo-key`:

```sh
curl http://127.0.0.1:8000/orders -H 'X-API-Key: demo-key' -H 'Content-Type: application/json' -d '{"region":"north","customer":"ada","amount":12.5,"quantity":3}'
# {"id":1001,"region":"north","customer":"ada","amount":12.5,"quantity":3}
```

## See it refuse bad requests

No key, status 401:

```sh
curl http://127.0.0.1:8000/orders -H 'Content-Type: application/json' -d '{"region":"north","customer":"ada","amount":12.5,"quantity":3}'
# {"detail":"Not authenticated"}
```

A quantity of 0, status 422. Nothing is saved:

```sh
curl http://127.0.0.1:8000/orders -H 'X-API-Key: demo-key' -H 'Content-Type: application/json' -d '{"region":"north","customer":"ada","amount":12.5,"quantity":0}'
# {"detail":[{"loc":["body","quantity"],"msg":"Input should be greater than or equal to 1","type":"greater_than_equal"}]}
```

An order that does not exist, status 404:

```sh
curl http://127.0.0.1:8000/orders/99999
# {"detail":"Not Found"}
```

<http://127.0.0.1:8000/docs> lists the endpoints and lets you call them from the browser.

## Make it yours

Change `demo-key` in `app.sql` before anyone else can reach the server. To add an endpoint, add a `CREATE ROUTE`
and restart. The [routes guide](../../docs/guide/routes-and-params.md) explains each part.

The `curl` commands on this page run in CI ([`test_examples.py`](../../test/python/test_examples.py)), so the answers
shown are the real ones.
