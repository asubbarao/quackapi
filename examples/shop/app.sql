-- An online shop API: accounts, products, carts, coupons, checkout and orders. See README.md in this folder.
--
--   export SHOP_SECRET="$(openssl rand -hex 32)"
--   export SHOP_ADMIN_EMAIL=boss@example.com SHOP_ADMIN_PASSWORD='at least 10 characters'
--   duckdb shop.duckdb -f examples/shop/app.sql
--
-- The file runs in full at every start. Tables keep their rows (IF NOT EXISTS); routes are defined again,
-- so after an edit a restart is the whole deployment.

LOAD quackapi;

-- Don't print a result for every statement below, and stop at the first error.
.mode trash
.bail on

-------------------------------------------------------------------------------------------------------------------
-- 1. Tables. Money is DECIMAL(12, 2), never DOUBLE. Constraints hold whatever a route does.
--
-- Requests that write at the same moment: the UPDATEs of one table must all have RETURNING, or none of them, or DuckDB
-- can lose one of two changes. It refuses RETURNING on a row that another table refers to. So in this file
--   users, products, orders (other tables refer to them)   never have it; a SELECT afterwards gives the answer
--   sessions, coupons, cart_items                          always have it
-- See "When requests write at the same time" in docs/guide/routes-and-params.md.
-------------------------------------------------------------------------------------------------------------------

CREATE TYPE IF NOT EXISTS user_role AS ENUM ('customer', 'admin');
CREATE TYPE IF NOT EXISTS order_status AS ENUM ('placed', 'paid', 'shipped', 'delivered', 'cancelled');
CREATE TYPE IF NOT EXISTS coupon_kind AS ENUM ('percent', 'amount');
CREATE TYPE IF NOT EXISTS product_sort AS ENUM ('name', '-name', 'price', '-price', 'newest');

CREATE SEQUENCE IF NOT EXISTS user_ids;
CREATE SEQUENCE IF NOT EXISTS category_ids;
CREATE SEQUENCE IF NOT EXISTS product_ids;
CREATE SEQUENCE IF NOT EXISTS order_ids START 1001;

CREATE TABLE IF NOT EXISTS users (
  id            INTEGER PRIMARY KEY DEFAULT nextval('user_ids'),
  email         VARCHAR NOT NULL UNIQUE,           -- always lower case
  password_hash VARCHAR NOT NULL,
  name          VARCHAR NOT NULL,
  role          user_role NOT NULL DEFAULT 'customer',
  created_at    TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- One row per login. Tokens name their session, so ending the session ends its tokens too.
CREATE TABLE IF NOT EXISTS sessions (
  id         UUID PRIMARY KEY DEFAULT uuid(),
  user_id    INTEGER NOT NULL REFERENCES users (id),
  refreshes  INTEGER NOT NULL DEFAULT 0,           -- the refresh token that counts is the one with this number
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  revoked_at TIMESTAMPTZ
);

CREATE TABLE IF NOT EXISTS categories (
  id   INTEGER PRIMARY KEY DEFAULT nextval('category_ids'),
  slug VARCHAR NOT NULL UNIQUE CHECK (regexp_full_match(slug, '[a-z0-9-]{1,40}')),
  name VARCHAR NOT NULL CHECK (length(name) BETWEEN 1 AND 80)
);

CREATE TABLE IF NOT EXISTS products (
  id          INTEGER PRIMARY KEY DEFAULT nextval('product_ids'),
  sku         VARCHAR NOT NULL UNIQUE CHECK (length(sku) BETWEEN 1 AND 40),
  name        VARCHAR NOT NULL CHECK (length(name) BETWEEN 1 AND 200),
  description VARCHAR NOT NULL DEFAULT '',
  category_id INTEGER NOT NULL REFERENCES categories (id),
  price       DECIMAL(12, 2) NOT NULL CHECK (price >= 0),
  stock       INTEGER NOT NULL DEFAULT 0 CHECK (stock >= 0),
  active      BOOLEAN NOT NULL DEFAULT true,       -- products are retired, not deleted: old orders refer to them
  created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS coupons (
  code         VARCHAR PRIMARY KEY CHECK (regexp_full_match(code, '[A-Z0-9-]{3,32}')),
  kind         coupon_kind NOT NULL,
  value        DECIMAL(12, 2) NOT NULL CHECK (value > 0),
  min_subtotal DECIMAL(12, 2) NOT NULL DEFAULT 0 CHECK (min_subtotal >= 0),
  max_uses     INTEGER CHECK (max_uses > 0),       -- NULL: no limit
  used         INTEGER NOT NULL DEFAULT 0 CHECK (used >= 0),
  expires_at   TIMESTAMPTZ,                        -- NULL: never
  active       BOOLEAN NOT NULL DEFAULT true,
  CHECK (kind <> 'percent' OR value <= 100),
  CHECK (max_uses IS NULL OR used <= max_uses)
);

CREATE TABLE IF NOT EXISTS cart_items (
  user_id    INTEGER NOT NULL REFERENCES users (id),
  product_id INTEGER NOT NULL REFERENCES products (id),
  quantity   INTEGER NOT NULL CHECK (quantity BETWEEN 1 AND 999),
  PRIMARY KEY (user_id, product_id)
);

CREATE TABLE IF NOT EXISTS orders (
  id          INTEGER PRIMARY KEY DEFAULT nextval('order_ids'),
  user_id     INTEGER NOT NULL REFERENCES users (id),
  status      order_status NOT NULL DEFAULT 'placed',
  ship_to     VARCHAR NOT NULL,
  coupon_code VARCHAR,
  subtotal    DECIMAL(12, 2) NOT NULL,
  discount    DECIMAL(12, 2) NOT NULL,
  total       DECIMAL(12, 2) NOT NULL,
  created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
  CHECK (discount BETWEEN 0 AND subtotal AND total = subtotal - discount)
);

-- Name and price are copied: a later change to the product does not change what was bought.
CREATE TABLE IF NOT EXISTS order_lines (
  order_id   INTEGER NOT NULL REFERENCES orders (id),
  product_id INTEGER NOT NULL REFERENCES products (id),
  sku        VARCHAR NOT NULL,
  name       VARCHAR NOT NULL,
  unit_price DECIMAL(12, 2) NOT NULL,
  quantity   INTEGER NOT NULL CHECK (quantity > 0),
  line_total DECIMAL(12, 2) NOT NULL,
  PRIMARY KEY (order_id, product_id)
);

-- What is in every cart, at today's prices. GET /cart and POST /checkout read the same view.
CREATE OR REPLACE VIEW cart_lines AS
SELECT c.user_id, c.product_id, p.sku, p.name, p.price AS unit_price, c.quantity,
       (p.price * c.quantity)::DECIMAL(12, 2) AS line_total,
       p.stock, p.active
FROM cart_items c JOIN products p ON p.id = c.product_id;

-- Exact: DECIMAL times DECIMAL. Never divide money, because DuckDB's / gives a DOUBLE.
CREATE OR REPLACE MACRO coupon_discount(kind, value, subtotal) AS
  CASE kind WHEN 'percent' THEN (subtotal * value * 0.01)::DECIMAL(12, 2)
            WHEN 'amount' THEN least(value, subtotal)
            ELSE 0 END;                            -- no coupon

-- The first admin comes from the environment. Later ones are promoted with PATCH /admin/users/:id.
SELECT error('The first start needs SHOP_ADMIN_EMAIL, and SHOP_ADMIN_PASSWORD with at least 10 characters')
WHERE NOT EXISTS (FROM users WHERE role = 'admin')
  AND (coalesce(getenv('SHOP_ADMIN_EMAIL'), '') = '' OR length(coalesce(getenv('SHOP_ADMIN_PASSWORD'), '')) < 10);

INSERT INTO users (email, password_hash, name, role)
SELECT lower(getenv('SHOP_ADMIN_EMAIL')), quackapi_hash_password(getenv('SHOP_ADMIN_PASSWORD')), 'Admin', 'admin'
WHERE NOT EXISTS (FROM users WHERE role = 'admin');

-------------------------------------------------------------------------------------------------------------------
-- 2. Sign-in. A short access token for requests, and a refresh token that only POST /auth/refresh takes.
--    Both work as a bearer token or as a cookie. The audience keeps one from being used as the other.
-------------------------------------------------------------------------------------------------------------------

-- The secret signs the tokens, so whoever knows it can be anyone. There is no default: without it the shop doesn't start.
SELECT error('Set SHOP_SECRET to at least 32 random characters, as from: openssl rand -hex 32')
WHERE length(coalesce(getenv('SHOP_SECRET'), '')) < 32;

CREATE OR REPLACE AUTH access AS JWT (
  SECRET getenv('SHOP_SECRET'), AUDIENCE 'shop', COOKIE '__Host-shop', TOKEN_URL '/auth/login');
CREATE OR REPLACE AUTH refresh AS JWT (
  SECRET getenv('SHOP_SECRET'), AUDIENCE 'shop-refresh', COOKIE '__Host-shop-refresh');

-- A signed token cannot be taken back, so every signed-in request also checks that its session is still open.
CREATE OR REPLACE MIDDLEWARE open_session BEFORE AS
SELECT quackapi_error(401, 'Your session has ended. Log in again', {'WWW-Authenticate': 'Bearer'})::BOOLEAN AS allow
WHERE $claims_sid IS NOT NULL
  AND NOT EXISTS (FROM sessions WHERE id = $claims_sid::UUID AND revoked_at IS NULL);

-- Everything under /admin needs a token with the scope "admin", which only admins get.
CREATE OR REPLACE GROUP admin WITH (prefix = '/admin', auth = access, scope = 'admin', tags = 'admin');

-- The answer of login and refresh: both tokens, in the body and as cookies.
CREATE OR REPLACE MACRO access_token(user_id, role, session_id) AS
  quackapi_sign_token('access', json_object('sub', user_id::VARCHAR, 'sid', session_id::VARCHAR, 'role', role::VARCHAR,
                                            'scope', CASE role::VARCHAR WHEN 'admin' THEN 'admin' ELSE '' END), 900);
CREATE OR REPLACE MACRO refresh_token(user_id, session_id, refreshes) AS
  quackapi_sign_token('refresh', json_object('sub', user_id::VARCHAR, 'sid', session_id::VARCHAR,
                                             'n', refreshes::VARCHAR), 2592000);
CREATE OR REPLACE MACRO session_cookie(name, token, seconds) AS
  name || '=' || token || '; Path=/; Max-Age=' || seconds || '; Secure; HttpOnly; SameSite=Lax';
CREATE OR REPLACE MACRO session_cookies(access_token, refresh_token) AS
  [session_cookie('__Host-shop', access_token, 900), session_cookie('__Host-shop-refresh', refresh_token, 2592000)];

CREATE OR REPLACE ROUTE signup POST '/auth/signup' STATUS 201 ENVELOPE object RATE LIMIT 30 PER 60
  SUMMARY 'Create a customer account' TAGS ('account')
  PARAM email VARCHAR MAX_LENGTH 254 PATTERN '^[^@\s]+@[^@\s]+\.[^@\s]+$' EXAMPLE 'ann@example.com'
  PARAM password VARCHAR MIN_LENGTH 10 MAX_LENGTH 200
  PARAM name VARCHAR MIN_LENGTH 1 MAX_LENGTH 80
  WITH (extra := 'forbid')
AS $$
  SELECT quackapi_error(409, 'This email address already has an account')
  FROM users WHERE email = lower($email);
  INSERT INTO users (email, password_hash, name)
  VALUES (lower($email), quackapi_hash_password($password), $name)
  RETURNING id, email, name, role, created_at;
$$;

CREATE OR REPLACE ROUTE login POST '/auth/login' ENVELOPE object RATE LIMIT 30 PER 60
  SUMMARY 'Log in' DESCRIPTION 'The username is the email address.' TAGS ('account')
  PARAM username VARCHAR EXAMPLE 'ann@example.com'
  PARAM password VARCHAR MAX_LENGTH 200
AS $$
  LET account AS SELECT id, role, password_hash FROM users WHERE email = lower($username);
  -- For an unknown address the hash is NULL, which is refused after as long as a wrong password takes. So neither the
  -- answer nor its time tells who has an account.
  SELECT quackapi_error(401, 'Wrong email or password', {'WWW-Authenticate': 'Bearer'})
  WHERE NOT quackapi_verify_password($password, (SELECT password_hash FROM account));
  LET opened AS INSERT INTO sessions (user_id) SELECT id FROM account RETURNING id, user_id;
  LET tokens AS
    SELECT access_token(user_id, role, opened.id) AS access_token, refresh_token(user_id, opened.id, 0) AS refresh_token
    FROM opened, account;
  SELECT access_token, refresh_token, 'bearer' AS token_type, 900 AS expires_in,
         session_cookies(access_token, refresh_token) AS set_cookie
  FROM tokens;
$$;

-- Each refresh token works once. A second use means that somebody else has a copy, so the session ends. That has to be
-- kept, and quackapi_error would undo it, which is why this route sets response_status instead.
CREATE OR REPLACE ROUTE refresh POST '/auth/refresh' ENVELOPE object REQUIRE refresh
  SUMMARY 'Swap a refresh token for a new pair of tokens' TAGS ('account')
AS $$
  LET renewed AS
    UPDATE sessions
    SET refreshes = CASE WHEN refreshes = $claims_n::INTEGER THEN refreshes + 1 ELSE refreshes END,
        revoked_at = CASE WHEN refreshes = $claims_n::INTEGER THEN NULL ELSE now() END
    WHERE id = $claims_sid::UUID AND revoked_at IS NULL
    RETURNING id, user_id, refreshes, revoked_at;
  LET tokens AS
    SELECT access_token(u.id, u.role, r.id) AS access_token, refresh_token(u.id, r.id, r.refreshes) AS refresh_token
    FROM renewed r JOIN users u ON u.id = r.user_id WHERE r.revoked_at IS NULL;
  SELECT access_token, refresh_token, 'bearer' AS token_type, 900 AS expires_in, NULL AS detail,
         200 AS response_status,
         session_cookies(access_token, refresh_token) AS set_cookie
  FROM tokens
  UNION ALL
  SELECT NULL, NULL, NULL, NULL, 'This refresh token was used before. Log in again', 401, NULL
  WHERE NOT EXISTS (FROM tokens);
$$;

CREATE OR REPLACE ROUTE logout POST '/auth/logout' ENVELOPE object REQUIRE access
  SUMMARY 'End this session: its tokens stop working at once' TAGS ('account')
AS $$
  UPDATE sessions SET revoked_at = now() WHERE id = $claims_sid::UUID RETURNING id;
  SELECT true AS ok, [session_cookie('__Host-shop', '', 0), session_cookie('__Host-shop-refresh', '', 0)] AS set_cookie;
$$;

CREATE OR REPLACE ROUTE me GET '/me' ENVELOPE object REQUIRE access
  SUMMARY 'Who am I' TAGS ('account')
AS SELECT id, email, name, role, created_at FROM users WHERE id = $claims_sub::INTEGER;

CREATE OR REPLACE ROUTE change_password PUT '/me/password' ENVELOPE object REQUIRE access RATE LIMIT 10 PER 60 BY token
  SUMMARY 'Change the password and end every other session' TAGS ('account')
  PARAM old_password VARCHAR MAX_LENGTH 200
  PARAM new_password VARCHAR MIN_LENGTH 10 MAX_LENGTH 200
AS $$
  SELECT quackapi_error(403, 'The old password is wrong')
  FROM users WHERE id = $claims_sub::INTEGER AND NOT quackapi_verify_password($old_password, password_hash);
  UPDATE users SET password_hash = quackapi_hash_password($new_password) WHERE id = $claims_sub::INTEGER;
  UPDATE sessions SET revoked_at = now()
  WHERE user_id = $claims_sub::INTEGER AND id <> $claims_sid::UUID AND revoked_at IS NULL RETURNING id;
  SELECT true AS ok;
$$;

-------------------------------------------------------------------------------------------------------------------
-- 3. The catalogue. Open to everyone; retired products are hidden.
-------------------------------------------------------------------------------------------------------------------

CREATE OR REPLACE ROUTE list_categories GET '/categories' TAGS ('catalogue')
  SUMMARY 'Categories, with the number of products in each'
AS
SELECT c.id, c.slug, c.name, count(p.id) AS products
FROM categories c LEFT JOIN products p ON p.category_id = c.id AND p.active
GROUP BY ALL ORDER BY c.name;

CREATE OR REPLACE ROUTE list_products GET '/products' ENVELOPE object TAGS ('catalogue')
  SUMMARY 'Search, filter, sort and page through the products'
  PARAM q VARCHAR DEFAULT NULL MAX_LENGTH 100 DESCRIPTION 'Words that must all be in the name, description or SKU'
  PARAM category VARCHAR[] DEFAULT NULL DESCRIPTION 'Slugs; repeat it for more than one'
  PARAM min_price DECIMAL(12, 2) DEFAULT NULL GE 0
  PARAM max_price DECIMAL(12, 2) DEFAULT NULL GE 0
  PARAM in_stock BOOLEAN DEFAULT false DESCRIPTION 'Only products that can be bought now'
  PARAM sort product_sort DEFAULT 'name'
  PARAM limit INTEGER DEFAULT 20 GE 1 LE 100
  PARAM offset INTEGER DEFAULT 0 GE 0
  WITH (extra := 'forbid')
AS
WITH hits AS (
  SELECT p.id, p.sku, p.name, c.slug AS category, p.price, p.stock
  FROM products p JOIN categories c ON c.id = p.category_id
  WHERE p.active
    AND ($q IS NULL OR list_bool_and([contains(lower(concat_ws(' ', p.sku, p.name, p.description)), word)
                                      FOR word IN string_split(lower(trim($q)), ' ')]))
    AND ($category IS NULL OR list_contains($category, c.slug))
    AND ($min_price IS NULL OR p.price >= $min_price)
    AND ($max_price IS NULL OR p.price <= $max_price)
    AND (NOT $in_stock OR p.stock > 0)
), ranked AS (
  SELECT *, row_number() OVER (ORDER BY
      CASE WHEN $sort = 'price' THEN price END ASC,
      CASE WHEN $sort = '-price' THEN price END DESC,
      CASE WHEN $sort = 'name' THEN name END ASC,
      CASE WHEN $sort = '-name' THEN name END DESC,
      CASE WHEN $sort = 'newest' THEN id END DESC, id) AS place
  FROM hits
)
SELECT (SELECT count(*) FROM hits) AS total, $limit AS "limit", $offset AS "offset",
       coalesce((SELECT list({id: id, sku: sku, name: name, category: category, price: price, stock: stock} ORDER BY place)
                 FROM ranked WHERE place > $offset AND place <= $offset::BIGINT + $limit), []) AS items;

CREATE OR REPLACE ROUTE get_product GET '/products/:id' ENVELOPE object EMPTY STATUS 404 TAGS ('catalogue')
  SUMMARY 'One product'
AS
SELECT p.id, p.sku, p.name, p.description, c.slug AS category, p.price, p.stock
FROM products p JOIN categories c ON c.id = p.category_id
WHERE p.id = $id::INTEGER AND p.active;

-------------------------------------------------------------------------------------------------------------------
-- 4. The cart. One per user, kept until checkout. The user is always the one in the token.
-------------------------------------------------------------------------------------------------------------------

CREATE OR REPLACE ROUTE get_cart GET '/cart' ENVELOPE object REQUIRE access TAGS ('cart')
  SUMMARY 'My cart, at today''s prices'
AS
SELECT coalesce(list({product_id: product_id, sku: sku, name: name, unit_price: unit_price, quantity: quantity,
                      line_total: line_total, available: active AND stock >= quantity} ORDER BY product_id), []) AS items,
       coalesce(sum(line_total), 0)::DECIMAL(12, 2) AS subtotal
FROM cart_lines WHERE user_id = $claims_sub::INTEGER;

CREATE OR REPLACE ROUTE set_cart_item PUT '/cart/items/:product_id' ENVELOPE object REQUIRE access TAGS ('cart')
  SUMMARY 'Put a product in my cart, or change how many'
  PARAM product_id INTEGER
  PARAM quantity INTEGER GE 1 LE 999
AS $$
  SELECT quackapi_error(404, 'There is no such product')
  WHERE NOT EXISTS (FROM products WHERE id = $product_id AND active);
  INSERT INTO cart_items VALUES ($claims_sub::INTEGER, $product_id, $quantity)
  ON CONFLICT DO UPDATE SET quantity = excluded.quantity RETURNING quantity;
  SELECT product_id, sku, name, unit_price, quantity, line_total, active AND stock >= quantity AS available
  FROM cart_lines WHERE user_id = $claims_sub::INTEGER AND product_id = $product_id;
$$;

CREATE OR REPLACE ROUTE remove_cart_item DELETE '/cart/items/:product_id' STATUS 204 EMPTY STATUS 404
  REQUIRE access TAGS ('cart') SUMMARY 'Take a product out of my cart'
AS DELETE FROM cart_items WHERE user_id = $claims_sub::INTEGER AND product_id = $product_id::INTEGER RETURNING product_id;

CREATE OR REPLACE ROUTE clear_cart DELETE '/cart' ENVELOPE object REQUIRE access TAGS ('cart') SUMMARY 'Empty my cart'
AS $$
  LET gone AS DELETE FROM cart_items WHERE user_id = $claims_sub::INTEGER RETURNING product_id;
  SELECT count(*) AS removed FROM gone;
$$;

-------------------------------------------------------------------------------------------------------------------
-- 5. Checkout and orders
-------------------------------------------------------------------------------------------------------------------

-- One transaction: any error leaves the cart, the stock and the coupon as they were. When two people buy the last one at
-- the same moment, quackapi runs one of the two requests again, and that one finds it gone.
CREATE OR REPLACE ROUTE checkout POST '/checkout' STATUS 201 ENVELOPE object REQUIRE access IDEMPOTENT TAGS ('orders')
  SUMMARY 'Order what is in my cart'
  DESCRIPTION 'Answers 409 when the cart is empty, a product is short, or the coupon does not apply.'
  PARAM ship_to VARCHAR MIN_LENGTH 5 MAX_LENGTH 300 EXAMPLE '1 Main Street, Springfield'
  PARAM coupon VARCHAR DEFAULT NULL MAX_LENGTH 32
  WITH (extra := 'forbid')
AS $$
  LET lines AS SELECT * FROM cart_lines WHERE user_id = $claims_sub::INTEGER;
  SELECT quackapi_error(409, 'Your cart is empty') WHERE NOT EXISTS (FROM lines);
  LET short AS
    SELECT list({product_id: product_id, sku: sku, wanted: quantity, available: if(active, stock, 0)} ORDER BY product_id)
             AS items
    FROM lines WHERE NOT active OR stock < quantity;
  SELECT quackapi_error(409, {message: 'Not enough in stock', items: items}) FROM short WHERE items IS NOT NULL;

  LET bill AS
    SELECT s.subtotal, c.code, c.min_subtotal, coupon_discount(c.kind, c.value, s.subtotal) AS discount,
           CASE WHEN $coupon IS NULL THEN NULL
                WHEN c.code IS NULL OR NOT c.active THEN 'There is no such coupon'
                WHEN c.expires_at <= now() THEN 'This coupon has expired'
                WHEN c.used >= c.max_uses THEN 'This coupon has been used up'
                WHEN s.subtotal < c.min_subtotal THEN 'This coupon needs a subtotal of at least ' || c.min_subtotal
           END AS problem
    FROM (SELECT sum(line_total)::DECIMAL(12, 2) AS subtotal FROM lines) s
    LEFT JOIN coupons c ON c.code = upper(trim($coupon));
  SELECT quackapi_error(409, problem) FROM bill WHERE problem IS NOT NULL;

  LET placed AS
    INSERT INTO orders (user_id, ship_to, coupon_code, subtotal, discount, total)
    SELECT $claims_sub::INTEGER, $ship_to, code, subtotal, discount, subtotal - discount FROM bill
    RETURNING *;
  INSERT INTO order_lines
  SELECT placed.id, product_id, sku, name, unit_price, quantity, line_total FROM lines, placed;
  UPDATE products SET stock = products.stock - lines.quantity FROM lines WHERE products.id = lines.product_id;
  UPDATE coupons SET used = used + 1 FROM bill WHERE coupons.code = bill.code RETURNING coupons.code;
  DELETE FROM cart_items WHERE user_id = $claims_sub::INTEGER;

  SELECT id, status, ship_to, coupon_code, subtotal, discount, total, created_at,
         (SELECT list({product_id: product_id, sku: sku, name: name, unit_price: unit_price, quantity: quantity,
                       line_total: line_total} ORDER BY product_id) FROM lines) AS lines,
         {'Location': '/orders/' || id} AS response_headers
  FROM placed;
$$;

-- Customers see their own orders. Admins see all of them.
CREATE OR REPLACE ROUTE list_orders GET '/orders' REQUIRE access TAGS ('orders')
  SUMMARY 'Order history, newest first' PAGINATE BY id DESC LIMIT 20 MAX 100
  PARAM status order_status DEFAULT NULL
  PARAM user_id INTEGER DEFAULT NULL DESCRIPTION 'For admins: the orders of one customer'
AS
SELECT id, user_id, status, coupon_code, subtotal, discount, total, created_at
FROM orders
WHERE (user_id = $claims_sub::INTEGER OR $claims_role = 'admin')
  AND ($status IS NULL OR status = $status)
  AND ($user_id IS NULL OR user_id = $user_id);

-- Somebody else's order is a 404, like one that does not exist.
CREATE OR REPLACE ROUTE get_order GET '/orders/:id' ENVELOPE object EMPTY STATUS 404 REQUIRE access TAGS ('orders')
  SUMMARY 'One order with its lines'
AS
SELECT o.id, o.user_id, o.status, o.ship_to, o.coupon_code, o.subtotal, o.discount, o.total, o.created_at,
       (SELECT list({product_id: l.product_id, sku: l.sku, name: l.name, unit_price: l.unit_price, quantity: l.quantity,
                     line_total: l.line_total} ORDER BY l.product_id)
        FROM order_lines l WHERE l.order_id = o.id) AS lines
FROM orders o
WHERE o.id = $id::INTEGER AND (o.user_id = $claims_sub::INTEGER OR $claims_role = 'admin');

-- Customers can cancel until the order is paid, admins until it is shipped. Stock and coupon go back.
CREATE OR REPLACE ROUTE cancel_order POST '/orders/:id/cancel' ENVELOPE object REQUIRE access TAGS ('orders')
  SUMMARY 'Cancel an order and return its stock'
  PARAM id INTEGER
AS $$
  LET found AS
    SELECT id, status, coupon_code FROM orders
    WHERE id = $id AND (user_id = $claims_sub::INTEGER OR $claims_role = 'admin');
  SELECT quackapi_error(404, 'Not Found') WHERE NOT EXISTS (FROM found);
  SELECT quackapi_error(409, 'This order is ' || status || ' and can no longer be cancelled') FROM found
  WHERE NOT (status = 'placed' OR (status = 'paid' AND $claims_role = 'admin'));
  UPDATE orders SET status = 'cancelled' WHERE id = $id;
  UPDATE products SET stock = stock + l.quantity FROM order_lines l
  WHERE l.order_id = $id AND products.id = l.product_id;
  UPDATE coupons SET used = used - 1 FROM found WHERE coupons.code = found.coupon_code RETURNING coupons.code;
  SELECT id, status, total FROM orders WHERE id = $id;
$$;

-------------------------------------------------------------------------------------------------------------------
-- 6. Administration. The group asks for the admin scope, so no route here has to.
-------------------------------------------------------------------------------------------------------------------

-- A DECIMAL(12, 2) field takes 1.999 and stores 2.00. For money that is a mistake to report, not to round away.
CREATE OR REPLACE MIDDLEWARE whole_cents BEFORE GROUP admin AS
WITH fields AS (
  SELECT field, TRY_CAST(TRY($body::JSON ->> field) AS DECIMAL(38, 12)) AS amount
  FROM unnest(['price', 'value', 'min_subtotal']) t(field)
)
SELECT quackapi_error(422, list({'loc': ['body', field], 'type': 'decimal_max_places',
                                 'msg': 'Input should have no more than 2 decimal places'}))::BOOLEAN AS allow
FROM fields WHERE amount <> round(amount, 2) HAVING count(*) > 0;

-- List, filter, sort, get, create and change, from the tables themselves.
CREATE OR REPLACE API FOR TABLE categories AT '/categories' WRITABLE GROUP admin;
CREATE OR REPLACE API FOR TABLE products AT '/products' WRITABLE (CREATE, UPDATE) GROUP admin;
CREATE OR REPLACE API FOR TABLE coupons AT '/coupons' KEY 'code' WRITABLE (CREATE, UPDATE, DELETE) GROUP admin;

-- PATCH sets the stock to a number. A delivery or a loss is a difference, which is right also while people buy.
CREATE OR REPLACE ROUTE adjust_stock POST '/products/:id/stock' GROUP admin ENVELOPE object
  SUMMARY 'Add to the stock, or take from it with a negative number'
  PARAM id INTEGER
  PARAM change INTEGER GE -1000000 LE 1000000
AS $$
  SELECT quackapi_error(404, 'Not Found') WHERE NOT EXISTS (FROM products WHERE id = $id);
  SELECT quackapi_error(409, 'Only ' || stock || ' in stock') FROM products WHERE id = $id AND stock + $change < 0;
  UPDATE products SET stock = stock + $change WHERE id = $id;
  SELECT id, sku, stock FROM products WHERE id = $id;
$$;

CREATE OR REPLACE ROUTE set_order_status PATCH '/orders/:id' GROUP admin ENVELOPE object
  SUMMARY 'Move an order on: placed, paid, shipped, delivered'
  DESCRIPTION 'To cancel, use POST /orders/{id}/cancel, which also returns the stock.'
  PARAM id INTEGER
  PARAM status order_status
AS $$
  LET found AS SELECT status FROM orders WHERE id = $id;
  SELECT quackapi_error(404, 'Not Found') WHERE NOT EXISTS (FROM found);
  SELECT quackapi_error(409, 'An order that is ' || status || ' cannot become ' || $status::VARCHAR) FROM found
  WHERE (status::VARCHAR, $status::VARCHAR) NOT IN (('placed', 'paid'), ('paid', 'shipped'), ('shipped', 'delivered'));
  UPDATE orders SET status = $status WHERE id = $id;
  SELECT id, user_id, status, total FROM orders WHERE id = $id;
$$;

CREATE OR REPLACE ROUTE list_users GET '/users' GROUP admin PAGINATE BY id LIMIT 50 MAX 200
  SUMMARY 'Accounts, with what they ordered'
AS
SELECT u.id, u.email, u.name, u.role, u.created_at, count(o.id) AS orders,
       coalesce(sum(o.total) FILTER (o.status <> 'cancelled'), 0)::DECIMAL(12, 2) AS spent
FROM users u LEFT JOIN orders o ON o.user_id = u.id
GROUP BY ALL;

-- Tokens carry the role, so a new role ends the sessions that have the old one.
CREATE OR REPLACE ROUTE set_role PATCH '/users/:id' GROUP admin ENVELOPE object
  SUMMARY 'Make somebody an admin, or a customer again'
  PARAM id INTEGER
  PARAM role user_role
AS $$
  SELECT quackapi_error(404, 'Not Found') WHERE NOT EXISTS (FROM users WHERE id = $id);
  SELECT quackapi_error(409, 'You cannot change your own role') WHERE $id = $claims_sub::INTEGER;
  UPDATE sessions SET revoked_at = now() WHERE user_id = $id AND revoked_at IS NULL RETURNING id;
  UPDATE users SET role = $role WHERE id = $id;
  SELECT id, email, name, role FROM users WHERE id = $id;
$$;

-------------------------------------------------------------------------------------------------------------------
-- 7. Serve
-------------------------------------------------------------------------------------------------------------------

.print Shop API is starting. Try /docs (press Ctrl-C to stop)
FROM quackapi_serve(
  coalesce(nullif(getenv('SHOP_PORT'), '')::INTEGER, 8000),
  block := true,
  drain_timeout_sec := 8,
  security_headers := true,
  hide_errors := true,
  http_client := 'httplib',          -- the shop calls no other service, so it needs no faster client
  trusted_proxies := '127.0.0.1',    -- the HTTPS proxy on this machine
  api_title := 'Shop API',
  api_version := '1.0.0',
  api_description := 'Browse, fill a cart and order. Log in with **Authorize**; the username is your email address.'
);
