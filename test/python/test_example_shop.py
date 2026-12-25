"""Starts examples/shop on a new database and checks every feature over HTTP, and the commands in its README.md.

Usage: test_example_shop.py <duckdb binary> [<quackapi extension>]
"""

import base64
import concurrent.futures as futures
import hashlib
import hmac
import json
import re
import signal
import sys
import tempfile
import time
from decimal import Decimal
from pathlib import Path
from urllib.parse import urlencode

from test_examples import App, Checks, check_curls, use_binaries

SECRET = "only-for-this-test-" * 3
ENVIRONMENT = {
    "SHOP_SECRET": SECRET,
    "SHOP_ADMIN_EMAIL": "Boss@Example.com",
    "SHOP_ADMIN_PASSWORD": "correct horse battery",
}
check = Checks()


def call(method, path, body=None, token=None, headers=None, raw=None, query=None):
    if query:
        path += "?" + urlencode(query, doseq=True)
    return shop.call(method, path, body, token, headers, raw=raw)


def busy_call(*request):
    """What the README tells clients: after a 409 with Retry-After, send the same request again."""
    for _ in range(5):
        answer = call(*request)
        if answer.status != 409 or not answer.headers["Retry-After"]:
            break
    return answer


def anywhere():
    """Another client address each time, so that the rate limit of the login does not stop the tests."""
    anywhere.n = getattr(anywhere, "n", 0) + 1
    return {"X-Forwarded-For": f"198.51.100.{anywhere.n % 250}"}


def signup(email, name="Customer", password="a long password"):
    answer = call("POST", "/auth/signup", {"email": email, "password": password, "name": name}, headers=anywhere())
    assert answer.status == 201, answer.text
    return answer.json


def login(email, password="a long password"):
    answer = call("POST", "/auth/login", {"username": email, "password": password}, headers=anywhere())
    assert answer.status == 200, answer.text
    return answer.json


def forge(claims, secret=SECRET, alg="HS256"):
    def part(data):
        return base64.urlsafe_b64encode(data).rstrip(b"=").decode()

    text = part(json.dumps({"alg": alg, "typ": "JWT"}).encode()) + "." + part(json.dumps(claims).encode())
    signature = "" if alg == "none" else part(hmac.new(secret.encode(), text.encode(), hashlib.sha256).digest())
    return text + "." + signature


def mistakes(answer):
    return [(tuple(m["loc"]), m["type"]) for m in answer.json["detail"]]


def cookies(answer):
    return {c.split("=", 1)[0]: c for c in answer.headers.get_all("Set-Cookie") or []}


def test_accounts():
    answer = call("POST", "/auth/signup", {"email": "Ann@Example.com", "password": "a long password", "name": "Ann"})
    check("signup", answer.status, 201)
    check("signup answer", sorted(answer.json), ["created_at", "email", "id", "name", "role"])
    check("signup email is lower case", (answer.json["email"], answer.json["role"]), ("ann@example.com", "customer"))
    answer = call("POST", "/auth/signup", {"email": "ANN@example.com", "password": "a long password", "name": "Ann"})
    check("signup twice", (answer.status, answer.json), (409, {"detail": "This email address already has an account"}))
    answer = call("POST", "/auth/signup", {"email": "nope", "password": "short"})
    check(
        "signup, all mistakes at once",
        (answer.status, mistakes(answer)),
        (
            422,
            [
                (("body", "email"), "string_pattern_mismatch"),
                (("body", "password"), "string_too_short"),
                (("body", "name"), "missing"),
            ],
        ),
    )
    answer = call(
        "POST",
        "/auth/signup",
        {"email": "eve@example.com", "password": "a long password", "name": "Eve", "role": "admin"},
    )
    check(
        "signup cannot pick a role", (answer.status, mistakes(answer)), (422, [(("body", "role"), "extra_forbidden")])
    )
    check(
        "signup, broken JSON",
        call("POST", "/auth/signup", raw="{oops", headers={"Content-Type": "application/json"}).status,
        422,
    )

    # The same new address many times at once makes one account.
    with futures.ThreadPoolExecutor(6) as pool:
        body = {"email": "race@example.com", "password": "a long password", "name": "Race"}
        got = sorted(a.status for a in pool.map(lambda _: call("POST", "/auth/signup", body), range(6)))
    check("signup race", got, [201] + [409] * 5)

    for who, password in (("ann@example.com", "wrong password"), ("nobody@example.com", "a long password")):
        answer = call("POST", "/auth/login", {"username": who, "password": password})
        check(f"login as {who} refused", (answer.status, answer.json), (401, {"detail": "Wrong email or password"}))

    answer = call("POST", "/auth/login", {"username": "ANN@example.com", "password": "a long password"})
    tokens = answer.json
    check("login", (answer.status, tokens["token_type"], tokens["expires_in"]), (200, "bearer", 900))
    jar = cookies(answer)
    check("login sets two cookies", sorted(jar), ["__Host-shop", "__Host-shop-refresh"])
    for cookie in jar.values():
        check("cookie flags", all(f in cookie for f in ("Path=/", "Secure", "HttpOnly", "SameSite=Lax")), True)
    form = call(
        "POST",
        "/auth/login",
        raw=urlencode({"username": "ann@example.com", "password": "a long password"}),
        headers={"Content-Type": "application/x-www-form-urlencoded"},
    )
    check("login with a form, as /docs does", form.status, 200)

    answer = call("GET", "/me", token=tokens["access_token"])
    check("me", (answer.status, answer.json["email"]), (200, "ann@example.com"))
    answer = call("GET", "/me")
    check(
        "no token",
        (answer.status, answer.json, answer.headers["WWW-Authenticate"][:6]),
        (401, {"detail": "Not authenticated"}, "Bearer"),
    )
    now = int(time.time())
    claims = json.loads(base64.urlsafe_b64decode(tokens["access_token"].split(".")[1] + "=="))
    check("a token made with the right secret works", call("GET", "/me", token=forge(claims)).status, 200)
    for name, token in {
        "garbage": "abc",
        "another secret": forge(claims, "x" * 40),
        "alg none": forge(claims, alg="none"),
        "expired": forge({**claims, "exp": now - 5}),
        "refresh token as access token": tokens["refresh_token"],
    }.items():
        check("token refused: " + name, call("GET", "/me", token=token).status, 401)
    check("access token as refresh token", call("POST", "/auth/refresh", token=tokens["access_token"]).status, 401)

    # Cookies: reads work, writes need the Origin of this site.
    cookie = {"Cookie": jar["__Host-shop"].split(";")[0]}
    check("cookie read", call("GET", "/me", headers=cookie).status, 200)
    check("cookie write without Origin", call("DELETE", "/cart", headers=cookie).status, 403)
    check(
        "cookie write from another site",
        call("DELETE", "/cart", headers={**cookie, "Origin": "https://evil.example"}).status,
        403,
    )
    check("cookie write from this site", call("DELETE", "/cart", headers={**cookie, "Origin": shop.base}).status, 200)

    # Refresh: each token once, and a copy ends the session.
    answer = call("POST", "/auth/refresh", token=tokens["refresh_token"])
    renewed = answer.json
    check("refresh", (answer.status, sorted(cookies(answer))), (200, ["__Host-shop", "__Host-shop-refresh"]))
    check("the new access token works", call("GET", "/me", token=renewed["access_token"]).status, 200)
    check("the new refresh token works", call("POST", "/auth/refresh", token=renewed["refresh_token"]).status, 200)
    answer = call("POST", "/auth/refresh", token=tokens["refresh_token"])
    check(
        "an old refresh token is refused",
        (answer.status, answer.json["detail"]),
        (401, "This refresh token was used before. Log in again"),
    )
    answer = call("GET", "/me", token=renewed["access_token"])
    check(
        "... and ends the session",
        (answer.status, answer.json),
        (401, {"detail": "Your session has ended. Log in again"}),
    )

    # The same refresh token twice at the same moment: at most one new pair.
    token = login("ann@example.com")["refresh_token"]
    with futures.ThreadPoolExecutor(4) as pool:
        got = sorted(a.status for a in pool.map(lambda _: call("POST", "/auth/refresh", token=token), range(4)))
    check("refresh race", (got[0], set(got[1:]) <= {401, 409}), (200, True))

    # An unknown address takes as long as a wrong password, so logins do not tell who has an account.
    def seconds(who):
        start = time.perf_counter()
        call("POST", "/auth/login", {"username": who, "password": "wrong password"})
        return time.perf_counter() - start

    # A busy machine only ever adds time, so the fastest of several rounds is the one to compare. Without the hash, an
    # unknown address would be refused about 50 times faster.
    rounds = [(seconds("ann@example.com"), seconds("nobody@example.com")) for _ in range(5)]
    known, unknown = map(min, zip(*rounds))
    check(f"login time {known:.3f} s and {unknown:.3f} s", 1 / 3 < known / unknown < 3, True)

    # Logout ends one session, not the others.
    one, two = login("ann@example.com"), login("ann@example.com")
    answer = call("POST", "/auth/logout", token=one["access_token"])
    check("logout", (answer.status, answer.json), (200, {"ok": True}))
    check("logout clears the cookies", ["Max-Age=0" in c for c in cookies(answer).values()], [True, True])
    check("after logout", call("GET", "/me", token=one["access_token"]).status, 401)
    check("after logout, refresh", call("POST", "/auth/refresh", token=one["refresh_token"]).status, 401)
    check("the other session goes on", call("GET", "/me", token=two["access_token"]).status, 200)

    # Password change ends the other sessions.
    three = login("ann@example.com")
    body = {"old_password": "wrong", "new_password": "a longer password"}
    check("password, wrong old one", call("PUT", "/me/password", body, two["access_token"]).status, 403)
    body["old_password"] = "a long password"
    check("password changed", call("PUT", "/me/password", body, two["access_token"]).json, {"ok": True})
    check("this session goes on", call("GET", "/me", token=two["access_token"]).status, 200)
    check("the other one ended", call("GET", "/me", token=three["access_token"]).status, 401)
    check(
        "the old password is gone",
        call("POST", "/auth/login", {"username": "ann@example.com", "password": "a long password"}).status,
        401,
    )
    return login("ann@example.com", "a longer password")["access_token"]


def test_catalogue(admin, ann):
    for method, path in (
        ("GET", "/admin/products"),
        ("POST", "/admin/products"),
        ("GET", "/admin/users"),
        ("PATCH", "/admin/orders/1001"),
        ("GET", "/admin/coupons"),
        ("POST", "/admin/products/1/stock"),
    ):
        body = {} if method != "GET" else None
        check(f"{method} {path} without a token", call(method, path, body).status, 401)
        check(f"{method} {path} as a customer", call(method, path, body, ann).status, 403)

    ids = {}
    for slug, name in (("tea", "Tea"), ("cups", "Cups"), ("books", "Books")):
        answer = call("POST", "/admin/categories", {"slug": slug, "name": name}, admin)
        check("create category", (answer.status, answer.json["slug"]), (201, slug))
        ids[slug] = answer.json["id"]
    check("category slug taken", call("POST", "/admin/categories", {"slug": "tea", "name": "T"}, admin).status, 409)
    check("category slug bad", call("POST", "/admin/categories", {"slug": "No Way", "name": "T"}, admin).status, 422)

    products = {}
    for sku, name, category, price, stock in (
        ("TEA-1", "Green Tea", "tea", "4.10", 100),
        ("TEA-2", "Black Tea", "tea", "3.35", 5),
        ("CUP-1", "Tea Cup", "cups", "12.99", 3),
        ("CUP-2", "Tall Mug", "cups", "9.95", 0),
        ("BOOK-1", "The Book of Tea 100%", "books", "0.07", 1000),
    ):
        # The price goes over the wire as the digits written here.
        raw = (
            json.dumps(
                {
                    "sku": sku,
                    "name": name,
                    "category_id": ids[category],
                    "stock": stock,
                    "description": "Sencha" if sku == "TEA-1" else "",
                }
            )[:-1]
            + f', "price": {price}}}'
        )
        answer = call("POST", "/admin/products", raw=raw, token=admin, headers={"Content-Type": "application/json"})
        check("create product " + sku, (answer.status, answer.json["price"]), (201, Decimal(price)))
        products[sku] = answer.json["id"]

    new = {"sku": "X-1", "name": "X", "category_id": ids["tea"], "price": 1}
    check("SKU taken", call("POST", "/admin/products", {**new, "sku": "TEA-1"}, admin).status, 409)
    check("no such category", call("POST", "/admin/products", {**new, "category_id": 999}, admin).status, 409)
    check("negative price", call("POST", "/admin/products", {**new, "price": -1}, admin).status, 422)
    for price in (1.999, "0.005", 1e-3):
        answer = call("POST", "/admin/products", {**new, "price": price}, admin)
        check(
            f"part of a cent {price}",
            (answer.status, mistakes(answer)),
            (422, [(("body", "price"), "decimal_max_places")]),
        )
    answer = call("POST", "/admin/products", {"sku": "X-1", "price": "dear", "colour": "red"}, admin)
    check(
        "several mistakes",
        (answer.status, sorted(m[0][1] for m in mistakes(answer))),
        (422, ["category_id", "colour", "name", "price"]),
    )

    path = f"/admin/products/{products['TEA-2']}"
    check("change a price", call("PATCH", path, {"price": 3.3}, admin).json["price"], Decimal("3.30"))
    check("change nothing else", call("GET", path, token=admin).json["name"], "Black Tea")
    check("change a product that is not there", call("PATCH", "/admin/products/999", {"price": 1}, admin).status, 404)
    call("PATCH", path, {"price": 3.35}, admin)
    check("stock up", call("POST", path + "/stock", {"change": 5}, admin).json["stock"], 10)
    check("stock down", call("POST", path + "/stock", {"change": -5}, admin).json["stock"], 5)
    answer = call("POST", path + "/stock", {"change": -6}, admin)
    check("stock below zero", (answer.status, answer.json), (409, {"detail": "Only 5 in stock"}))
    check("stock of nothing", call("POST", "/admin/products/999/stock", {"change": 1}, admin).status, 404)

    def skus(**query):
        answer = call("GET", "/products", query=query)
        return [i["sku"] for i in answer.json["items"]] if answer.status == 200 else answer.status

    check("all, by name", skus(), ["TEA-2", "TEA-1", "CUP-2", "CUP-1", "BOOK-1"])
    check("by price", skus(sort="price"), ["BOOK-1", "TEA-2", "TEA-1", "CUP-2", "CUP-1"])
    check("by price, dearest first", skus(sort="-price"), ["CUP-1", "CUP-2", "TEA-1", "TEA-2", "BOOK-1"])
    check("newest", skus(sort="newest")[0], "BOOK-1")
    check("search", skus(q="tea"), ["TEA-2", "TEA-1", "CUP-1", "BOOK-1"])
    check("search, two words", skus(q="cup TEA"), ["CUP-1"])
    check("search in the description", skus(q="sencha"), ["TEA-1"])
    check("search, % is a character", skus(q="%"), ["BOOK-1"])
    check("search, quotes are characters", skus(q="' OR 1=1 --"), [])
    check("one category", skus(category="cups"), ["CUP-2", "CUP-1"])
    check("two categories", skus(category=["cups", "books"]), ["CUP-2", "CUP-1", "BOOK-1"])
    check("price range", skus(min_price="3.35", max_price="9.95", sort="price"), ["TEA-2", "TEA-1", "CUP-2"])
    check("in stock", skus(in_stock="true"), ["TEA-2", "TEA-1", "CUP-1", "BOOK-1"])
    answer = call("GET", "/products", query={"sort": "price", "limit": 2, "offset": 2})
    check("page", (answer.json["total"], [i["sku"] for i in answer.json["items"]]), (5, ["TEA-1", "CUP-2"]))
    check(
        "past the last page",
        call("GET", "/products?offset=50").json,
        {"total": 5, "limit": 20, "offset": 50, "items": []},
    )
    for query in (
        {"limit": 0},
        {"limit": 101},
        {"offset": -1},
        {"sort": "colour"},
        {"min_price": "x"},
        {"colour": "red"},
    ):
        check(f"bad query {query}", call("GET", "/products", query=query).status, 422)
    check(
        "categories",
        [(c["slug"], c["products"]) for c in call("GET", "/categories").json],
        [("books", 1), ("cups", 2), ("tea", 2)],
    )
    answer = call("GET", f"/products/{products['TEA-1']}")
    check(
        "one product",
        (answer.json, '"price":4.10' in answer.text or '"price":4.1' in answer.text),
        (
            {
                "id": products["TEA-1"],
                "sku": "TEA-1",
                "name": "Green Tea",
                "description": "Sencha",
                "category": "tea",
                "price": Decimal("4.10"),
                "stock": 100,
            },
            True,
        ),
    )
    check("no such product", (call("GET", "/products/999").status, call("GET", "/products/x").status), (404, 422))
    return products


def test_cart(ann, bob, products):
    tea, black, cup, mug = (products[s] for s in ("TEA-1", "TEA-2", "CUP-1", "CUP-2"))
    check("cart without a token", call("GET", "/cart").status, 401)
    check("empty cart", call("GET", "/cart", token=ann).json, {"items": [], "subtotal": 0})
    answer = call("PUT", f"/cart/items/{tea}", {"quantity": 1}, ann)
    check("add to cart", (answer.status, answer.json["line_total"]), (200, Decimal("4.10")))
    call("PUT", f"/cart/items/{tea}", {"quantity": 3}, ann)
    call("PUT", f"/cart/items/{black}", {"quantity": 2}, ann)
    call("PUT", f"/cart/items/{mug}", {"quantity": 1}, ann)
    cart = call("GET", "/cart", token=ann).json
    check(
        "cart",
        ([(i["sku"], i["quantity"], i["line_total"], i["available"]) for i in cart["items"]], cart["subtotal"]),
        (
            [
                ("TEA-1", 3, Decimal("12.30"), True),
                ("TEA-2", 2, Decimal("6.70"), True),
                ("CUP-2", 1, Decimal("9.95"), False),
            ],
            Decimal("28.95"),
        ),
    )
    check("carts are apart", call("GET", "/cart", token=bob).json["items"], [])
    for body in ({"quantity": 0}, {"quantity": 1000}, {"quantity": 1.5}, {"quantity": "x"}, {}):
        check(f"bad quantity {body}", call("PUT", f"/cart/items/{tea}", body, ann).status, 422)
    check("no such product", call("PUT", "/cart/items/999", {"quantity": 1}, ann).status, 404)
    check("remove", call("DELETE", f"/cart/items/{mug}", token=ann).status, 204)
    check("remove twice", call("DELETE", f"/cart/items/{mug}", token=ann).status, 404)
    # The same line many times at once: one of them wins, and nobody gets an error.
    with futures.ThreadPoolExecutor(8) as pool:
        got = list(pool.map(lambda n: call("PUT", f"/cart/items/{cup}", {"quantity": n}, bob).status, range(1, 9)))
    check("cart race", got, [200] * 8)
    check("cart race, one line", len(call("GET", "/cart", token=bob).json["items"]), 1)
    check("clear", call("DELETE", "/cart", token=bob).json, {"removed": 1})


def test_checkout(admin, ann, bob, products):
    def stock(sku):
        return call("GET", f"/admin/products/{products[sku]}", token=admin).json["stock"]

    ship = {"ship_to": "1 Main Street, Springfield"}
    check("checkout without a token", call("POST", "/checkout", ship).status, 401)
    answer = call("POST", "/checkout", ship, bob)
    check("empty cart", (answer.status, answer.json), (409, {"detail": "Your cart is empty"}))
    check("no address", mistakes(call("POST", "/checkout", {}, ann)), [(("body", "ship_to"), "missing")])

    answer = call("POST", "/checkout", ship, ann)
    order = answer.json
    check(
        "checkout",
        (answer.status, answer.headers["Location"], order["status"]),
        (201, f"/orders/{order['id']}", "placed"),
    )
    check("totals", (order["subtotal"], order["discount"], order["total"]), (Decimal("19.00"), 0, Decimal("19.00")))
    check(
        "lines",
        [(l["sku"], l["quantity"], l["unit_price"], l["line_total"]) for l in order["lines"]],
        [("TEA-1", 3, Decimal("4.10"), Decimal("12.30")), ("TEA-2", 2, Decimal("3.35"), Decimal("6.70"))],
    )
    check("stock taken", (stock("TEA-1"), stock("TEA-2")), (97, 3))
    check("cart emptied", call("GET", "/cart", token=ann).json["items"], [])

    # Short stock: nothing at all changes.
    call("PUT", f"/cart/items/{products['TEA-1']}", {"quantity": 2}, bob)
    call("PUT", f"/cart/items/{products['TEA-2']}", {"quantity": 4}, bob)
    answer = call("POST", "/checkout", ship, bob)
    check(
        "short",
        (answer.status, answer.json),
        (
            409,
            {
                "detail": {
                    "message": "Not enough in stock",
                    "items": [{"product_id": products["TEA-2"], "sku": "TEA-2", "wanted": 4, "available": 3}],
                }
            },
        ),
    )
    check("short, stock kept", (stock("TEA-1"), stock("TEA-2")), (97, 3))
    check("short, cart kept", len(call("GET", "/cart", token=bob).json["items"]), 2)
    check("short, no order", call("GET", "/orders", token=bob).json, [])

    # The same checkout sent twice, as after a lost connection.
    call("PUT", f"/cart/items/{products['TEA-2']}", {"quantity": 1}, bob)
    key = {"Idempotency-Key": "try-1"}
    first, second = call("POST", "/checkout", ship, bob, key), call("POST", "/checkout", ship, bob, key)
    check("repeat", (first.status, second.status, second.headers["Idempotent-Replayed"]), (201, 201, "true"))
    check(
        "repeat, one order",
        (first.json["id"] == second.json["id"], len(call("GET", "/orders", token=bob).json)),
        (True, 1),
    )
    check(
        "the same key for another request", call("POST", "/checkout", {"ship_to": "Elsewhere 5"}, bob, key).status, 422
    )

    # A retired product cannot be bought, and is gone from the catalogue.
    book = products["BOOK-1"]
    call("PUT", f"/cart/items/{book}", {"quantity": 1}, bob)
    call("PATCH", f"/admin/products/{book}", {"active": False}, admin)
    check("retired: catalogue", call("GET", f"/products/{book}").status, 404)
    check("retired: checkout", call("POST", "/checkout", ship, bob).json["detail"]["items"][0]["available"], 0)
    call("PATCH", f"/admin/products/{book}", {"active": True}, admin)
    call("DELETE", "/cart", token=bob)

    # Who sees what.
    mine = f"/orders/{order['id']}"
    check("my order", call("GET", mine, token=ann).json["lines"], order["lines"])
    check("not somebody else's", (call("GET", mine, token=bob).status, call("GET", mine).status), (404, 401))
    check("an admin sees it", call("GET", mine, token=admin).json["id"], order["id"])
    check("my history", [o["id"] for o in call("GET", "/orders", token=ann).json], [order["id"]])
    check(
        "asking for another user gives nothing",
        call("GET", f"/orders?user_id={first.json['id'] and call('GET', '/me', token=bob).json['id']}", token=ann).json,
        [],
    )
    check(
        "all orders for an admin",
        [o["id"] for o in call("GET", "/orders", token=admin).json],
        [first.json["id"], order["id"]],
    )
    page = call("GET", "/orders?limit=1", token=admin)
    link = re.match(r'<(\?[^>]+)>; rel="next"', page.headers["Link"] or "")
    check("page 1", ([o["id"] for o in page.json], bool(link)), ([first.json["id"]], True))
    page = call("GET", "/orders" + link[1], token=admin)
    check("page 2", ([o["id"] for o in page.json], page.headers["Link"]), ([order["id"]], None))
    check("filter by status", call("GET", "/orders?status=shipped", token=admin).json, [])
    check("filter by a status that is none", call("GET", "/orders?status=lost", token=admin).status, 422)

    # A later price does not change an old order.
    call("PATCH", f"/admin/products/{products['TEA-1']}", {"price": 99}, admin)
    check("old orders keep their price", call("GET", mine, token=ann).json["total"], Decimal("19.00"))
    call("PATCH", f"/admin/products/{products['TEA-1']}", {"price": 4.1}, admin)

    # Cancel and move on.
    check("cancel somebody else's", call("POST", mine + "/cancel", token=bob).status, 404)
    answer = call("POST", mine + "/cancel", token=ann)
    check(
        "cancel",
        (answer.status, answer.json),
        (200, {"id": order["id"], "status": "cancelled", "total": Decimal("19.00")}),
    )
    check("cancel returns the stock", (stock("TEA-1"), stock("TEA-2")), (98, 4))
    answer = call("POST", mine + "/cancel", token=ann)
    check(
        "cancel twice",
        (answer.status, answer.json),
        (409, {"detail": "This order is cancelled and can no longer be cancelled"}),
    )
    his = f"/admin/orders/{first.json['id']}"
    check(
        "ship before it is paid",
        call("PATCH", his, {"status": "shipped"}, admin).json,
        {"detail": "An order that is placed cannot become shipped"},
    )
    check("status is none", call("PATCH", his, {"status": "lost"}, admin).status, 422)
    for status in ("paid", "shipped", "delivered"):
        check(status, call("PATCH", his, {"status": status}, admin).json["status"], status)
    check("too late to cancel", call("POST", f"/orders/{first.json['id']}/cancel", token=bob).status, 409)
    check("no such order", call("PATCH", "/admin/orders/1", {"status": "paid"}, admin).status, 404)
    return order["id"]


def test_coupons(admin, ann, products):
    def buy(quantity, coupon, sku="BOOK-1"):
        call("PUT", f"/cart/items/{products[sku]}", {"quantity": quantity}, ann)
        answer = call("POST", "/checkout", {"ship_to": "1 Main Street", "coupon": coupon}, ann)
        if answer.status != 201:
            call("DELETE", "/cart", token=ann)
            return answer.status, answer.json["detail"]
        order = answer.json
        return str(order["subtotal"]), str(order["discount"]), str(order["total"])

    for coupon in (
        {"code": "TEN", "kind": "percent", "value": 10},
        {"code": "FIVER", "kind": "amount", "value": 5},
        {"code": "BIG", "kind": "amount", "value": 1, "min_subtotal": 50},
        {"code": "OLD", "kind": "percent", "value": 10, "expires_at": "2020-01-01T00:00:00Z"},
        {"code": "ONCE", "kind": "percent", "value": 50, "max_uses": 1},
    ):
        check("create coupon", call("POST", "/admin/coupons", coupon, admin).status, 201)
    check(
        "coupon taken",
        call("POST", "/admin/coupons", {"code": "TEN", "kind": "percent", "value": 1}, admin).status,
        409,
    )
    check(
        "coupon over 100%",
        call("POST", "/admin/coupons", {"code": "ALL", "kind": "percent", "value": 101}, admin).status,
        422,
    )
    check("coupon kind", call("POST", "/admin/coupons", {"code": "ALL", "kind": "gift", "value": 1}, admin).status, 422)

    def numbers(*got):
        return tuple(Decimal(x) for x in got)

    check("10% of 0.35 is 0.04 (half a cent goes up)", numbers(*buy(5, "ten")), numbers("0.35", "0.04", "0.31"))
    check("10% of 0.21 is 0.02", numbers(*buy(3, " TEN ")), numbers("0.21", "0.02", "0.19"))
    check("never below zero", numbers(*buy(3, "FIVER")), numbers("0.21", "0.21", "0"))
    check("minimum", buy(1, "BIG"), (409, "This coupon needs a subtotal of at least 50.00"))
    check("expired", buy(1, "OLD"), (409, "This coupon has expired"))
    check("unknown", buy(1, "NOPE"), (409, "There is no such coupon"))
    check("once", numbers(*buy(2, "ONCE")), numbers("0.14", "0.07", "0.07"))
    check("used up", buy(1, "ONCE"), (409, "This coupon has been used up"))
    last = call("GET", "/orders?limit=1", token=ann).json[0]
    call("POST", f"/orders/{last['id']}/cancel", token=ann)
    check("a cancelled order gives the coupon back", call("GET", "/admin/coupons/ONCE", token=admin).json["used"], 0)
    call("PATCH", "/admin/coupons/ONCE", {"active": False}, admin)
    check("switched off", buy(1, "ONCE"), (409, "There is no such coupon"))
    check("delete", call("DELETE", "/admin/coupons/FIVER", token=admin).status, 204)
    check("deleted", call("GET", "/admin/coupons/FIVER", token=admin).status, 404)


def test_concurrent_checkouts(admin, products):
    """12 people want 1 of 7, with a coupon that works 3 times; meanwhile an admin edits the product."""
    category = call("GET", "/categories").json[0]["id"]
    scarce = call(
        "POST",
        "/admin/products",
        {"sku": "RARE", "name": "Rare", "category_id": category, "price": 10, "stock": 7},
        admin,
    ).json["id"]
    call("POST", "/admin/coupons", {"code": "FEW", "kind": "percent", "value": 10, "max_uses": 3}, admin)
    tokens = []
    for n in range(12):
        signup(f"buyer{n}@example.com")
        tokens.append(login(f"buyer{n}@example.com")["access_token"])
        call("PUT", f"/cart/items/{scarce}", {"quantity": 1}, tokens[-1])

    def buy(n):
        body = {"ship_to": "1 Main Street"}
        headers = {"Idempotency-Key": f"buyer-{n}"} if n % 2 else {}
        return busy_call("POST", "/checkout", body, tokens[n], headers)

    def edit(n):
        return busy_call("PATCH", f"/admin/products/{scarce}", {"description": f"edit {n}"}, admin)

    with futures.ThreadPoolExecutor(16) as pool:
        edits = [pool.submit(edit, n) for n in range(4)]
        answers = list(pool.map(buy, range(12)))
        check("edits meanwhile", [e.result().status for e in edits], [200] * 4)
    check("7 get one, 5 do not", sorted(a.status for a in answers), [201] * 7 + [409] * 5)
    check(
        "the others are told why",
        {a.json["detail"]["message"] for a in answers if a.status == 409},
        {"Not enough in stock"},
    )
    check("sold out", call("GET", f"/products/{scarce}").json["stock"], 0)
    check("order numbers differ", len({a.json["id"] for a in answers if a.status == 201}), 7)

    # A coupon that works 3 times, for 6 at once.
    call("POST", f"/admin/products/{scarce}/stock", {"change": 100}, admin)
    for token in tokens:
        call("DELETE", "/cart", token=token)
        call("PUT", f"/cart/items/{scarce}", {"quantity": 1}, token)
    with futures.ThreadPoolExecutor(6) as pool:
        got = [
            a.status
            for a in pool.map(
                lambda t: busy_call("POST", "/checkout", {"ship_to": "1 Main Street", "coupon": "FEW"}, t), tokens[:6]
            )
        ]
    check("coupon race", sorted(got), [201] * 3 + [409] * 3)
    check("coupon race, count", call("GET", "/admin/coupons/FEW", token=admin).json["used"], 3)

    # One cart, sent 6 times at once without a key: one order.
    with futures.ThreadPoolExecutor(6) as pool:
        got = [
            a.status
            for a in pool.map(
                lambda _: busy_call("POST", "/checkout", {"ship_to": "1 Main Street"}, tokens[11]), range(6)
            )
        ]
    check("one cart, one order", sorted(got), [201] + [409] * 5)
    check("stock adds up", call("GET", f"/products/{scarce}").json["stock"], 96)

    # Deliveries while people buy: both are differences, so none gets lost.
    def mix(n):
        if n % 2:
            return busy_call("POST", f"/admin/products/{scarce}/stock", {"change": 10}, admin).status
        return busy_call("POST", "/checkout", {"ship_to": "1 Main Street"}, tokens[6 + n // 2]).status

    with futures.ThreadPoolExecutor(8) as pool:
        got = list(pool.map(mix, range(8)))
    check("deliveries and orders", got, [201, 200] * 4)
    check("deliveries and orders, stock", call("GET", f"/products/{scarce}").json["stock"], 96 + 40 - 4)


def test_admin_users(admin, products):
    users = call("GET", "/admin/users?limit=200", token=admin).json
    check("no hash in the list", sorted(users[0]), ["created_at", "email", "id", "name", "orders", "role", "spent"])
    bob = next(u for u in users if u["email"] == "bob@example.com")
    boss = next(u for u in users if u["role"] == "admin")
    old = login("bob@example.com")["access_token"]
    check("promote", call("PATCH", f"/admin/users/{bob['id']}", {"role": "admin"}, admin).json["role"], "admin")
    check("the old token ends", call("GET", "/me", token=old).status, 401)
    new = login("bob@example.com")["access_token"]
    check("the new one is an admin's", call("GET", "/admin/users", token=new).status, 200)
    call("PATCH", f"/admin/users/{bob['id']}", {"role": "customer"}, admin)
    check("demoted at once", call("GET", "/admin/users", token=new).status, 401)
    check("not yourself", call("PATCH", f"/admin/users/{boss['id']}", {"role": "customer"}, admin).status, 409)
    check("no such user", call("PATCH", "/admin/users/9999", {"role": "admin"}, admin).status, 404)


def test_http_and_docs():
    check("unknown path", (call("GET", "/nope").status, call("GET", "/nope").json), (404, {"detail": "Not Found"}))
    answer = call("PATCH", "/products", {})
    check("wrong method", (answer.status, answer.headers["Allow"]), (405, "GET, HEAD"))
    answer = call("GET", "/products")
    check(
        "security headers",
        (answer.headers["X-Content-Type-Options"], answer.headers["X-Frame-Options"]),
        ("nosniff", "DENY"),
    )
    check("docs page", ("swagger" in call("GET", "/docs").text.lower(), call("GET", "/redoc").status), (True, 200))
    api = call("GET", "/openapi.json").json
    check("title", api["info"]["title"], "Shop API")
    check("every route is described", len([m for p in api["paths"].values() for m in p]) >= 35, True)
    check(
        "every tag",
        {t for p in api["paths"].values() for m in p.values() for t in m.get("tags", [])},
        {"account", "catalogue", "cart", "orders", "admin"},
    )
    flows = [s["flows"]["password"]["tokenUrl"] for s in api["components"]["securitySchemes"].values() if "flows" in s]
    check("Authorize asks /auth/login", flows, ["/auth/login"])
    sort = next(p for p in api["paths"]["/products"]["get"]["parameters"] if p["name"] == "sort")["schema"]
    kinds = api["components"]["schemas"][sort["$ref"].rsplit("/", 1)[1]]["enum"]
    check("sort values", kinds, ["name", "-name", "price", "-price", "newest"])


def test_rate_limit():
    for _ in range(40):
        answer = call(
            "POST", "/auth/login", {"username": "nobody@example.com"}, headers={"X-Forwarded-For": "203.0.113.9"}
        )
        if answer.status == 429:
            break
    check("too many logins", (answer.status, int(answer.headers["Retry-After"] or 0) > 0), (429, True))
    check(
        "another address is not held up",
        call("POST", "/auth/login", {}, headers={"X-Forwarded-For": "203.0.113.10"}).status,
        422,
    )


def test_restore(folder):
    """The other way to restart: keep the definitions in the database, and serve them without app.sql."""
    global shop
    shop = App("shop", folder, ENVIRONMENT, "SHOP_PORT")
    script = (shop.folder / "app.sql").read_text()
    (shop.folder / "save.sql").write_text(
        script.replace("\nFROM quackapi_serve(", "\nFROM quackapi_save();\nFROM quackapi_serve(")
    )
    (shop.folder / "restore.sql").write_text(
        re.search("^LOAD .*", script, re.M)[0]
        + f"\nFROM quackapi_serve({shop.port}, restore := true, block := true, http_client := 'httplib');\n"
    )
    shop.start("save.sql")
    token = login("boss@example.com", "correct horse battery")["access_token"]
    paths = set(call("GET", "/openapi.json").json["paths"])
    shop.stop()
    shop.start("restore.sql")
    try:
        check("restored: every path", set(call("GET", "/openapi.json").json["paths"]), paths)
        check("restored: an admin", call("GET", "/admin/users", token=token).status, 200)
        check("restored: nobody else", call("GET", "/admin/users").status, 401)
        call("POST", "/auth/logout", token=token)
        check("restored: sessions are checked", call("GET", "/me", token=token).status, 401)
    finally:
        shop.stop()


def test_refuses_to_start_without_secrets(folder):
    """No secret and no admin password have a default: the shop says what is missing and does not start."""
    app = App("shop", folder, ENVIRONMENT, "SHOP_PORT")
    for missing, value in (
        ("SHOP_ADMIN_EMAIL", ""),
        ("SHOP_ADMIN_PASSWORD", ""),
        ("SHOP_ADMIN_PASSWORD", "too short"),
        ("SHOP_SECRET", ""),
        ("SHOP_SECRET", "too short"),
    ):
        ran = app.run("app.sql", **{missing: value})
        check(f"starting with {missing}={value!r}", (ran.returncode != 0, missing in ran.stderr), (True, True))


def test_readme(folder):
    app = App("shop", folder, {**ENVIRONMENT, "SHOP_ADMIN_EMAIL": "boss@example.com"}, "SHOP_PORT").start()
    try:
        page = (app.folder / "README.md").read_text()
        print(f"examples/shop/README.md: {check_curls(page, app.base)} commands answer as shown")
    finally:
        app.stop()


def main(folder):
    global shop
    shop = App("shop", folder / "main", ENVIRONMENT, "SHOP_PORT").start()
    log = shop.log
    try:
        admin = login("boss@example.com", "correct horse battery")["access_token"]
        ann = test_accounts()
        signup("bob@example.com", "Bob")
        bob = login("bob@example.com")["access_token"]
        products = test_catalogue(admin, ann)
        test_cart(ann, bob, products)
        order = test_checkout(admin, ann, bob, products)
        test_coupons(admin, ann, products)
        test_concurrent_checkouts(admin, products)
        test_admin_users(admin, products)
        test_http_and_docs()

        # Restart: the same rows, routes, sessions and tokens.
        call("PUT", f"/cart/items/{products['TEA-1']}", {"quantity": 2}, ann)
        paths = ["/products", "/categories", "/cart", "/orders", f"/orders/{order}"]
        before = [call("GET", p, token=ann).text for p in paths]
        api = call("GET", "/openapi.json").json
        check("a clean stop", shop.stop(), 0)
        shop.start()
        check("after a restart", [call("GET", p, token=ann).text for p in paths], before)
        check("after a restart, the API", call("GET", "/openapi.json").json, api)
        users = call("GET", "/admin/users?limit=200", token=admin).json
        check("one admin", len([u for u in users if u["role"] == "admin"]), 1)
        placed = call("POST", "/checkout", {"ship_to": "1 Main Street"}, ann)
        check("ordering goes on", placed.status, 201)
        # A crash right after an answer loses nothing that was answered.
        shop.stop(signal.SIGKILL)
        shop.start()
        check(
            "after a crash", call("GET", f"/orders/{placed.json['id']}", token=ann).json["lines"], placed.json["lines"]
        )
        test_rate_limit()
    finally:
        shop.stop()
    printed = log.read_text()
    check("no secret in the log", [w for w in (SECRET, "a long password", ann, admin) if w in printed], [])
    check("no 500 in the log", [line for line in printed.splitlines() if '"status":5' in line], [])
    test_restore(folder / "restore")
    test_refuses_to_start_without_secrets(folder / "refuse")
    test_readme(folder / "readme")
    check.finish("examples/shop", log)


if __name__ == "__main__":
    use_binaries(sys.argv)
    with tempfile.TemporaryDirectory() as name:
        main(Path(name))
