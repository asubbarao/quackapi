-- The shop that app.py builds with FastAPI, as Quackapi routes. compare.py asks both the same questions.
-- The server needs LOAD quackapi first; compare.py does it.

CREATE TYPE genre AS ENUM ('fiction', 'science', 'poetry');
CREATE SEQUENCE book_ids START 1;
CREATE TABLE books (
  id INTEGER PRIMARY KEY DEFAULT nextval('book_ids'),
  title VARCHAR NOT NULL,
  isbn VARCHAR UNIQUE,
  genre genre,
  price DECIMAL(8, 2) CHECK (price >= 0),
  published DATE
);
INSERT INTO books (title, isbn, genre, price, published) VALUES
  ('Dune', '9780441013593', 'fiction', 9.99, '1965-08-01'),
  ('Cosmos', '9780345539434', 'science', 14.50, '1980-10-12');
CREATE TABLE users (name VARCHAR PRIMARY KEY, password VARCHAR NOT NULL);
INSERT INTO users VALUES ('ann', quackapi_hash_password('correct horse'));
CREATE TABLE sent_mail (address VARCHAR);
CREATE TABLE loans (id INTEGER PRIMARY KEY, reader VARCHAR);
CREATE TABLE loan_books (loan INTEGER, book INTEGER REFERENCES books (id));

CREATE TABLE authors (id INTEGER PRIMARY KEY, name VARCHAR NOT NULL);
INSERT INTO authors SELECT i, 'Author ' || i FROM range(1, 101) t(i);
CREATE TABLE essays (
  id INTEGER PRIMARY KEY,
  author_id INTEGER NOT NULL REFERENCES authors (id),
  title VARCHAR NOT NULL,
  words INTEGER NOT NULL CHECK (words > 0),
  published DATE
);
INSERT INTO essays SELECT i, 1 + i % 100, 'Essay ' || i, 100 + i, DATE '2020-01-01' + i::INTEGER FROM range(1, 2001) t(i);

CREATE AUTH staff AS API_KEY;
SELECT * FROM quackapi_add_api_key('staff', 'staff-key', 'sam');
CREATE AUTH people AS BASIC (SELECT password FROM users WHERE name = $username);
CREATE AUTH session AS JWT (SECRET 'a secret of the side-by-side shop', TOKEN_URL '/token');
CREATE QUEUE mail;

CREATE ROUTE list_books GET '/books' SUMMARY 'List books' TAGS ('books')
  PARAM genre genre[] DEFAULT NULL
  PARAM since DATE DEFAULT NULL
  PARAM limit INTEGER DEFAULT 10 GE 1 LE 100
AS SELECT * FROM books
   WHERE ($genre IS NULL OR list_contains($genre, genre)) AND ($since IS NULL OR published >= $since)
   ORDER BY id LIMIT $limit;

CREATE ROUTE get_book GET '/books/:id' TAGS ('books') ENVELOPE object PARAM id INTEGER AS
SELECT * FROM books WHERE id = $id
UNION ALL
SELECT quackapi_error(404, 'No book ' || $id), NULL, NULL, NULL, NULL, NULL
WHERE NOT EXISTS (FROM books WHERE id = $id);

CREATE ROUTE add_book POST '/books' STATUS 201 TAGS ('books') ENVELOPE object
  PARAM title VARCHAR MIN_LENGTH 1
  PARAM isbn VARCHAR PATTERN '^[0-9]{13}$'
  PARAM genre genre
  PARAM price DECIMAL(8, 2) GE 0
  PARAM published DATE DEFAULT NULL
AS INSERT INTO books (title, isbn, genre, price, published)
   VALUES ($title, $isbn, $genre, $price, $published)
   RETURNING *, '/books/' || id AS location;

CREATE ROUTE delete_book DELETE '/books/:id' STATUS 204 REQUIRE staff PARAM id INTEGER AS
DELETE FROM books WHERE id = $id RETURNING id;

CREATE ROUTE order_books POST '/orders' TAGS ('books') ENVELOPE object
  BODY TYPE '{"customer": "VARCHAR", "items": [{"book": "INTEGER", "quantity": "INTEGER"}]}' AS
SELECT CASE WHEN total BETWEEN 1 AND 100 THEN total ELSE quackapi_error(422, 'Order 1 to 100 books') END AS books
FROM (SELECT coalesce(list_sum([item.quantity FOR item IN $body.items]), 0)::BIGINT AS total);

CREATE ROUTE login POST '/login' ENVELOPE object AS
SELECT coalesce(
  (SELECT 'welcome ' || name FROM users WHERE name = $name AND quackapi_verify_password($password, password)),
  quackapi_error(401, 'Wrong name or password', {'WWW-Authenticate': 'Basic'})) AS message;

CREATE ROUTE export GET '/export.csv' FORMAT csv PARAM rows BIGINT DEFAULT 10 WITH (stream := true) AS
SELECT i AS id, 'Book ' || i AS title, i % 100 AS price FROM range($rows) t(i);

CREATE ROUTE upload POST '/upload' ENVELOPE object AS
SELECT $file_filename AS name, length($file::VARCHAR) AS size;

CREATE ROUTE signup POST '/signup' STATUS 202 ENVELOPE object AS
SELECT quackapi_enqueue('mail', to_json({'to': $address::VARCHAR})::VARCHAR) IS NOT NULL AS queued;

CREATE ROUTE page GET '/page' AS SELECT '<h1>Books</h1>' AS html;
CREATE ROUTE visit GET '/visit' PARAM seen VARCHAR COOKIE DEFAULT 'no' AS
SELECT $seen AS seen, 'seen=yes; HttpOnly' AS set_cookie;
CREATE ROUTE files GET '/files/{name:path}' ENVELOPE object AS SELECT $name AS name;
CREATE ROUTE slow GET '/slow' ENVELOPE object AS
SELECT count(*) AS n FROM range(100000000000) t(i) WHERE hash(i) = 1;

CREATE GRAPHQL FOR TABLE authors, essays WRITABLE (CREATE);
CREATE GRAPHQL FOR ROUTE get_book;

CREATE STREAM prices GET '/prices' AS SELECT id, price FROM books WHERE id <= 2 ORDER BY id;
CREATE STREAM echo WS '/echo' AS SELECT upper($message) AS said;

CREATE ROUTE lend POST '/loans' STATUS 201 TAGS ('books') ENVELOPE object
  PARAM id INTEGER PARAM reader VARCHAR PARAM books INTEGER[] MIN_ITEMS 1 WITH (extra := 'forbid')
AS $$
  INSERT INTO loans VALUES ($id, $reader);
  INSERT INTO loan_books SELECT $id, unnest($books);
  SELECT $id AS id, len($books) AS books
$$;
CREATE ROUTE loans GET '/loans' ENVELOPE object AS SELECT count(*) AS loans FROM loans;

CREATE ROUTE photos POST '/photos' ENVELOPE object PARAM photos UPLOAD[] MAX_ITEMS 3 AS
SELECT [p.filename FOR p IN $photos] AS names, list_sum([p.size FOR p IN $photos])::BIGINT AS size;

CREATE ROUTE me GET '/me' REQUIRE people ENVELOPE object AS SELECT $claims_sub AS name;
CREATE ROUTE token POST '/token' ENVELOPE object PARAM username VARCHAR PARAM password VARCHAR AS
SELECT quackapi_sign_token('session', {'sub': name}::JSON, 3600) AS access_token, 'bearer' AS token_type
FROM users WHERE name = $username AND quackapi_verify_password($password, password)
UNION ALL
SELECT quackapi_error(401, 'Wrong name or password'), NULL
WHERE NOT EXISTS (FROM users WHERE name = $username AND quackapi_verify_password($password, password));
CREATE ROUTE hello GET '/hello' REQUIRE session OPTIONAL ENVELOPE object AS
SELECT 'hello ' || coalesce($claims_sub, 'stranger') AS message;

CREATE ROUTE count POST '/count' FORMAT sse PARAM upto INTEGER AS
SELECT 'tick' AS sse_event, i AS n FROM range($upto) t(i);

CREATE ROUTE partner GET '/partner' CORS 'https://partner.example' ENVELOPE object AS SELECT 'yes' AS partner;
CREATE ERROR HANDLER FOR 404 AS SELECT '<h1>Nothing here</h1>' AS html WHERE $accept = 'text/html';
CREATE MOUNT old_shop AT '/old' TO 'http://127.0.0.1:29394';
