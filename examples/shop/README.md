# Example: an online shop API

Accounts, a catalogue, carts, coupons, checkout, orders and administration, in one SQL file, [`app.sql`](app.sql).
If this is your first look at quackapi, start with the smaller [orders example](../orders/README.md).

From the top folder of this repository, with [DuckDB 2.0](https://duckdb.org/install):

```sh
duckdb -c "INSTALL quackapi FROM community"     # once
export SHOP_SECRET="$(openssl rand -hex 32)"    # signs the tokens; keep it, or a restart logs everybody out
export SHOP_ADMIN_EMAIL=boss@example.com SHOP_ADMIN_PASSWORD='correct horse battery'
duckdb shop.duckdb -f examples/shop/app.sql
```

It serves on <http://127.0.0.1:8000> until you press Ctrl-C. `SHOP_PORT` changes the port. The first start makes the
admin account, so choose a password of your own. Without a secret or an admin the shop refuses to start and says what is
missing. Rows are kept in `shop.duckdb`, and `app.sql` runs again at every start: to deploy a change, edit it and
restart.

## Try it

In another terminal. The commands use [`jq`](https://jqlang.org) to take the token out of an answer.

The admin logs in and fills the shop:

```sh
ADMIN=$(curl http://127.0.0.1:8000/auth/login -H 'Content-Type: application/json' -d '{"username":"boss@example.com","password":"correct horse battery"}' | jq -r .access_token)

curl http://127.0.0.1:8000/admin/categories -H "Authorization: Bearer $ADMIN" -H 'Content-Type: application/json' -d '{"slug":"tea","name":"Tea"}'
# {"id":1,"slug":"tea","name":"Tea"}

curl http://127.0.0.1:8000/admin/products -H "Authorization: Bearer $ADMIN" -H 'Content-Type: application/json' -d '{"sku":"TEA-1","name":"Green Tea","category_id":1,"price":4.10,"stock":10}'
# {"id":1,"sku":"TEA-1","name":"Green Tea","description":"","category_id":1,"price":4.10,"stock":10,"active":true,"created_at":"…"}

curl http://127.0.0.1:8000/admin/coupons -H "Authorization: Bearer $ADMIN" -H 'Content-Type: application/json' -d '{"code":"TEN","kind":"percent","value":10}'
# {"code":"TEN","kind":"percent","value":10.00,"min_subtotal":0.00,"max_uses":null,"used":0,"expires_at":null,"active":true}
```

A customer signs up, looks around and buys:

```sh
curl http://127.0.0.1:8000/auth/signup -H 'Content-Type: application/json' -d '{"email":"ann@example.com","password":"a long password","name":"Ann"}'
# {"id":2,"email":"ann@example.com","name":"Ann","role":"customer","created_at":"…"}

ANN=$(curl http://127.0.0.1:8000/auth/login -H 'Content-Type: application/json' -d '{"username":"ann@example.com","password":"a long password"}' | jq -r .access_token)

curl 'http://127.0.0.1:8000/products?q=tea&max_price=5&sort=-price'
# {"total":1,"limit":20,"offset":0,"items":[{"id":1,"sku":"TEA-1","name":"Green Tea","category":"tea","price":4.10,"stock":10}]}

curl -X PUT http://127.0.0.1:8000/cart/items/1 -H "Authorization: Bearer $ANN" -H 'Content-Type: application/json' -d '{"quantity":3}'
# {"product_id":1,"sku":"TEA-1","name":"Green Tea","unit_price":4.10,"quantity":3,"line_total":12.30,"available":true}

curl http://127.0.0.1:8000/checkout -H "Authorization: Bearer $ANN" -H 'Idempotency-Key: 1' -H 'Content-Type: application/json' -d '{"ship_to":"1 Main Street","coupon":"TEN"}'
# {"id":1001,"status":"placed","ship_to":"1 Main Street","coupon_code":"TEN","subtotal":12.30,"discount":1.23,"total":11.07,"created_at":"…","lines":[{"product_id":1,"sku":"TEA-1","name":"Green Tea","unit_price":4.10,"quantity":3,"line_total":12.30}]}
```

The stock went down, and the admin moves the order on:

```sh
curl http://127.0.0.1:8000/products/1
# {"id":1,"sku":"TEA-1","name":"Green Tea","description":"","category":"tea","price":4.10,"stock":7}

curl -X PATCH http://127.0.0.1:8000/admin/orders/1001 -H "Authorization: Bearer $ADMIN" -H 'Content-Type: application/json' -d '{"status":"paid"}'
# {"id":1001,"user_id":2,"status":"paid","total":11.07}
```

## See it refuse bad requests

An empty cart, status 409, and a customer who tries an admin's address, status 403:

```sh
curl http://127.0.0.1:8000/checkout -H "Authorization: Bearer $ANN" -H 'Content-Type: application/json' -d '{"ship_to":"1 Main Street"}'
# {"detail":"Your cart is empty"}

curl http://127.0.0.1:8000/admin/users -H "Authorization: Bearer $ANN"
# {"detail":"Not enough permissions"}
```

<http://127.0.0.1:8000/docs> lists every endpoint, and its **Authorize** button logs you in.

## What to know

- **Tokens.** The access token lasts 15 minutes. `POST /auth/refresh`, with the refresh token as the bearer, gives a new
  pair. Each refresh token works once, and a second use ends the session. Logout, a new password (for the other
  sessions) and a new role end sessions at once. Browsers can use the cookies instead.
- **Checkout** is one transaction. 409 means that the cart is empty, something is short (`detail.items` says what), or
  the coupon does not apply, and that nothing was changed. Send an `Idempotency-Key`, so that a repeat after a lost
  connection gives the first order again. A 409 with `Retry-After` means: send the same request again.
- **Money** is exact: decimals with two places, in and out. Prices with a part of a cent are refused. Read the numbers
  as decimals (`parse_float=Decimal` in Python).
- **Products** are retired with `{"active": false}`, not deleted. Orders keep the name and price of the day.
- **On the internet**, put an [HTTPS proxy](../../docs/guide/https.md) on the same machine in front. The cookies need
  HTTPS.

## What it shows

| In `app.sql` | Guide |
|---|---|
| Sign-up, login, access and refresh tokens, sessions that end | [Sign-in](../../docs/guide/auth.md) |
| Admin routes made from tables, behind one scope | [Table API](../../docs/guide/table-api.md), [groups](../../docs/guide/groups.md) |
| Checkout: several statements that all happen or none does | [Routes](../../docs/guide/routes-and-params.md#several-statements-in-one-route) |
| Orders that a repeated request doesn't place twice | [Idempotency](../../docs/guide/idempotency.md) |
| A check that every admin route shares | [Middleware](../../docs/MIDDLEWARE.md) |

[`test_example_shop.py`](../../test/python/test_example_shop.py) runs the `curl` commands on this page in CI, and checks
the rest of the shop: races for the last product, refunds, a restart and a crash.
