-- Dual surface: same tables, REST and GraphQL, both resolve to SQL.
--
--   GET  /users              → CREATE ROUTE handler SELECT
--   POST /gql  { users … }   → CREATE GRAPHQL ROUTE → one SELECT for the whole query
--
-- Run (sequential session — LOAD first):
--   duckdb < examples/dual_surface.sql
-- Or interactive: paste after LOAD quackapi;
--
-- In-process checks use quackapi_request (no TCP). For live HTTP, add:
--   SELECT * FROM quackapi_serve(18090);

LOAD quackapi;

CREATE OR REPLACE TABLE users AS
SELECT 1 AS id, 'ada' AS name
UNION ALL
SELECT 2, 'grace';
ALTER TABLE users ADD PRIMARY KEY (id);

CREATE OR REPLACE TABLE posts AS
SELECT 10 AS id, 1 AS user_id, 'hello' AS title;
ALTER TABLE posts ADD PRIMARY KEY (id);

-- Wire 1: ordinary HTTP — you write the SQL.
CREATE OR REPLACE ROUTE list_users GET '/users' AS
SELECT id, name FROM users ORDER BY id;

CREATE OR REPLACE ROUTE get_user GET '/users/:id' AS
SELECT id, name FROM users WHERE id = $id::INTEGER;

-- Wire 2: GraphQL — the client picks tables, columns and relations.
-- A foreign key would make this relation by itself. These tables have none.
CREATE OR REPLACE GRAPHQL RELATION author ON posts (user_id) REFERENCES users (id) INVERSE posts;
CREATE OR REPLACE GRAPHQL ROUTE app POST '/gql' FROM users, posts WRITABLE (CREATE) LIMIT 50;

-- REST
SELECT 'REST /users' AS wire, status, decode(body) AS body
FROM quackapi_request('GET', '/users');

SELECT 'REST /users/1' AS wire, status, decode(body) AS body
FROM quackapi_request('GET', '/users/1');

-- GraphQL (same tables)
SELECT 'GQL multi-root' AS wire, status, decode(body) AS body
FROM quackapi_request(
	'POST',
	'/gql',
	'{"query":"{ users { id name } posts { id title } }"}'
);

SELECT 'GQL nested' AS wire, status, decode(body) AS body
FROM quackapi_request(
	'POST',
	'/gql',
	'{"query":"{ users(where: {name: {startswith: \"a\"}}) { name posts(limit: 5) { title author { name } } } }"}'
);

SELECT 'GQL mutation' AS wire, status, decode(body) AS body
FROM quackapi_request(
	'POST',
	'/gql',
	'{"query":"mutation { create_posts(input: {id: 11, user_id: 2, title: \"hi\"}) { id author { name } } }"}'
);

SELECT 'GQL schema' AS wire, status, decode(body) AS body
FROM quackapi_request('GET', '/gql/schema');

-- The built-in /graphql has a list of tables of its own.
CREATE OR REPLACE GRAPHQL FOR TABLE users;

SELECT 'GQL built-in' AS wire, status, decode(body) AS body
FROM quackapi_request(
	'POST',
	'/graphql',
	'{"query":"{ users { name } }"}'
);

SELECT name, method, path, tables, writable_tables, "limit"
FROM quackapi_graphql_routes();
