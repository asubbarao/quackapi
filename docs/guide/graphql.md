# GraphQL

Name the tables, and clients can ask for the columns, related rows, filters and totals they need in one request. The
schema comes from the tables: columns become fields, and foreign keys become relations.

```sql
CREATE TABLE authors (id INTEGER PRIMARY KEY, name VARCHAR NOT NULL);
CREATE TABLE posts (
  id INTEGER PRIMARY KEY,
  author_id INTEGER REFERENCES authors (id),
  title VARCHAR NOT NULL,
  likes INTEGER DEFAULT 0
);
INSERT INTO authors VALUES (1, 'Ada'), (2, 'Grace');
INSERT INTO posts VALUES (1, 1, 'On engines', 10), (2, 1, 'On numbers', 7), (3, 2, 'On compilers', 12);

CREATE GRAPHQL FOR TABLE authors, posts WRITABLE;

SELECT * FROM quackapi_serve(8000);
```

```sh
curl -s http://127.0.0.1:8000/graphql -H 'Content-Type: application/json' -d '
  {"query": "{ authors { name posts(order_by: [{likes: desc}], limit: 1) { title likes } } }"}'
# {"data":{"authors":[{"name":"Ada","posts":[{"title":"On engines","likes":10}]},{"name":"Grace","posts":[{"title":"On compilers","likes":12}]}]}}
```

Open `http://127.0.0.1:8000/graphql` in a browser for GraphiQL, a page that completes and runs queries. It loads its
scripts from unpkg.com, so it needs internet access. `docs := false` in `quackapi_serve` switches it off.

A table is in the schema only when you name it. All tables of one query are read by **one SQL statement**, however deep
the query nests, so a list of 100 authors with their posts is not 101 queries.

## Queries

For a table `posts` with the key `id`:

| Field | Answers with |
|---|---|
| `posts(where, order_by, limit, offset, after)` | rows |
| `posts_by_id(id)` | one row, or null |
| `posts_aggregate(where)` | `count`, and `sum`, `avg`, `min`, `max` and `count_distinct` of each column they fit |
| `posts_groups(by, where, order_by, limit, offset)` | the same per group, with the group's columns under `key` |

A field name may only have letters, digits and `_`, so other characters in a table or column name become `_`.
`GET /graphql/schema.graphql` returns the whole schema as text.

```graphql
query Popular($least: Int!) {
  posts(where: {likes: {gte: $least}, author: {name: {startswith: "A"}}}, order_by: [{likes: desc}]) {
    title
    author { name }
  }
  posts_groups(by: [author_id], order_by: [{sum: {likes: desc}}]) {
    key { author_id }
    count
    sum { likes }
  }
}
```

Variables, fragments, aliases, `@skip`, `@include`, several operations in one document and introspection work as the
[GraphQL specification](https://spec.graphql.org) says, so client libraries and code generators can use the endpoint.

### Filters

The operators are those of the [table API](table-api.md#filters):

| Operator | Meaning |
|---|---|
| `eq`, `ne`, `gt`, `gte`, `lt`, `lte` | compare |
| `in` | one of a list of up to 100 |
| `contains`, `icontains`, `startswith` | parts of a text; `icontains` ignores case |
| `isnull` | `true` or `false` |

Conditions next to each other must all hold. `AND` and `OR` take a list, and `NOT` takes one filter. A relation in a
filter asks for rows that have a related row like that: `authors(where: {posts: {likes: {gt: 9}}})`.

### Order and pages

Pass `order_by` as a list with one column per entry, because GraphQL does not promise to keep the order of the names in
one object. Nulls come last. The primary key is always the final tie-breaker, so pages do not overlap.

A list answers with 100 rows unless `limit` says otherwise, and with at most 1,000. For long lists use `after` with the
last key you have seen, which stays fast on every page: `posts(after: 200, limit: 50)`. It works with the key's own
order, ascending or descending.

### Types

| Column | GraphQL type |
|---|---|
| `INTEGER` and smaller | `Int` |
| `BIGINT` and larger | `BigInt`, a JSON number |
| `DOUBLE`, `FLOAT` | `Float` |
| `DECIMAL` | `Decimal`, a JSON number with every digit |
| `DATE`, `TIME`, `TIMESTAMP`, `UUID` | `Date`, `Time`, `Timestamp`, `UUID`, as text |
| `ENUM` | an enum, when all its values are valid GraphQL names, else `String` |
| `LIST` of one of the types above, such as `VARCHAR[]` | a list, such as `[String]` |
| other lists, `STRUCT`, `MAP`, `JSON` | `JSON` |
| anything else | `String` |

JavaScript rounds numbers beyond 2^53. A client that needs such a number exactly can send it as a string.

## Relations

A foreign key makes two fields. `posts.author_id REFERENCES authors` gives a post its `author` and an author their
`posts`, with `posts_aggregate` beside it. When a name is taken, or two foreign keys lead to the same table, the
field is called after its column too, such as `posts_by_editor_id`.

For tables without a foreign key, or for better names, say how they belong together:

```sql
CREATE GRAPHQL RELATION writer ON posts (author_id) REFERENCES authors (id) INVERSE articles;
```

This replaces the two fields that the foreign key made. Both tables need to be in the API.

## Mutations

Tables are read-only unless they are `WRITABLE`. `WRITABLE (CREATE, UPDATE)` allows only some of the three:

| Field | Does |
|---|---|
| `create_posts(input)` | adds a row |
| `update_posts(id, input)` | changes only the columns sent; null when no row has the key |
| `delete_posts(id)` | removes a row and answers with it as it was; null when no row has the key |

```graphql
mutation {
  create_posts(input: {id: 4, author_id: 2, title: "On ships"}) { id author { name } }
  update_posts(id: 1, input: {likes: 11}) { likes }
}
```

The writes of one mutation run in order in **one transaction**. When one of them fails, none of them happened. Writes
that collide with another request are tried again, as in the [table API](table-api.md). A table needs a primary key of
one column to be `WRITABLE`, and a view cannot be.

## Routes as fields

A query you wrote yourself can be part of the same API:

```sql
CREATE ROUTE top_authors GET '/top-authors'
  PARAM least INTEGER DEFAULT 1
  AS SELECT name, sum(likes) AS likes FROM authors JOIN posts ON author_id = authors.id
     GROUP BY name HAVING sum(likes) >= $least ORDER BY likes DESC;

CREATE GRAPHQL FOR ROUTE top_authors;
```

```graphql
{ top_authors(least: 13) { name likes } }
```

A `GET` route becomes a query field, and every other method a mutation field. Path, query and body parameters become
arguments. The columns of the `SELECT` become the fields of the answer. Both have the [types](#types) of a table's columns;
a `PARAM tags VARCHAR[]` takes `[String!]`, and a user-defined `ENUM` keeps its name.

The route runs as it does for any request, with the caller's credentials: `REQUIRE`, rate limits, middleware,
validation and row policies all apply. If it refuses, its field is null, `errors` says why, and the rest of the query
is still answered. A route saves its own changes, so one request cannot mix it with the table mutations above. One
request can call up to 20 routes, one after the other.

Routes that answer with bytes, stream their rows, or take an `UPLOAD`, a `FILE`, `BODY BLOB` or `BODY ARROW` and the like cannot be fields. A
route of [several statements](routes-and-params.md#several-statements-in-one-route) can.

## Several APIs, and who may use them

`/graphql` needs no sign-in. For anything else make a GraphQL route, with its own path, tables and limits:

```sql
CREATE AUTH staff AS API_KEY;

CREATE GRAPHQL ROUTE internal POST '/internal/graphql'
  FROM authors WRITABLE, posts WRITABLE (UPDATE), ROUTE top_authors
  REQUIRE staff
  LIMIT 50
  WITH (max_depth = 6, max_rows = 20000, introspection = false);
```

`REQUIRE` takes any [auth scheme](auth.md), and `SCOPE 'graph:read'` after it asks for
[scopes](api-keys.md#scopes). A request counts once towards an API key's quota, plus once for each route field that has a
`REQUIRE` of its own. With [one database per tenant](auth.md#one-database-per-tenant) each caller gets the schema and rows
of their own tenant. `LIMIT` is how many rows a list has when the query gives no `limit`.

[Row access and masking policies](policies.md) apply to each table wherever a query reaches it: as a list, through a
relation, in a filter, in an order or in a total. A caller cannot learn about hidden rows by counting or filtering, and
filters compare with the masked value. Constraints are the exception: they hold over all rows, so
[a refused write can tell something about hidden ones](policies.md#what-constraints-give-away).

- On an endpoint without `REQUIRE`, a table with a policy is not in the schema at all.
- A view over a table with a policy is refused to everyone, because the policy does not say what the view may show.
- A mutation only finds rows the caller may see, cannot create a row or move it to where the caller could not see it,
  and cannot write to a column that is masked for the caller.
- A table whose key has a masking policy has no `_by_` field and no mutations.

[Middleware](../MIDDLEWARE.md) and `RATE LIMIT` belong to routes and do not run for table fields.

## Limits

A short query can ask for a lot. These limits are checked before anything runs, over all
fields of a request together:

| Limit | Default | Change it with |
|---|---|---|
| Levels of nested fields | 10 | `WITH (max_depth = n)`, `SET GLOBAL quackapi_graphql_max_depth` |
| Rows, counting every list at its `limit` | 100,000 | `WITH (max_rows = n)`, `SET GLOBAL quackapi_graphql_max_rows` |
| Lists, totals and relations, also in filters | 100 | |
| Conditions in filters | 1,000 | |
| Fields | 5,000 | |
| Fragments inside fragments | 50 | |
| Fields and variables, added up over every operation in the document | 200,000 | |
| Arguments, counting a variable each time it is used | 64 MiB, and twice the variables sent | |
| Mutations in one request | 100 | |
| Length of the query text | 64 KiB | |

`authors(limit: 100) { posts(limit: 100) { id } }` counts as 100 + 100 × 100 rows, whatever is in the tables. The rows
of route fields are not counted; the route decides how many it has. The server's
[limits on time and size](../RESOURCE_LIMITS.md) apply as well.

`introspection = false`, or `SET GLOBAL quackapi_graphql_introspection = false`, hides the schema from everyone, and
errors no longer suggest names. It does not protect data. Use `REQUIRE` and policies for that.

## Over HTTP

| Request | Answer |
|---|---|
| `POST <path>` with `{"query", "variables", "operationName"}` as JSON | the result |
| `GET <path>?query=…&variables=…` | the result of a query; a mutation is refused with 405 |
| `GET <path>` from a browser | GraphiQL |
| `GET <path>/schema.graphql` | the schema as text |
| `GET <path>/schema` | tables and columns as JSON |

A request that asks for `application/graphql-response+json` gets status 400 when its query is refused. Other clients get
200 with `errors`, as most of them expect. Every error has a code in `extensions.code`:

| Code | Meaning |
|---|---|
| `GRAPHQL_PARSE_FAILED`, `GRAPHQL_VALIDATION_FAILED` | the query is not valid for this schema |
| `BAD_USER_INPUT` | a value is wrong, or breaks a `CHECK` |
| `CONFLICT` | a duplicate key, a foreign key, or a row that others keep changing |
| `UNAUTHENTICATED`, `FORBIDDEN` | sign in, or a policy says no |
| `NOT_FOUND`, `RATE_LIMITED` | what a route field's own 404 or 429 becomes |
| `QUERY_TOO_COMPLEX`, `TIMEOUT` | over a limit |
| `EXECUTION_FAILED` | anything else; with [`hide_errors`](running-a-server.md#which-sites-and-hosts-may-use-it) only `Internal Server Error` |

[Error handlers](headers-cookies-redirects.md#your-own-error-pages) change the answers of routes, not these messages. A
route field that fails with a 5xx which a handler replaces only says its status.

## Keeping and listing

GraphQL definitions are [saved in the database file](after-a-restart.md) with the rest. List them with
`quackapi_graphql_tables()`, `quackapi_graphql_relations()` and `quackapi_graphql_routes()`. The statements are in the
[DDL reference](../reference/ddl.md#5-create-graphql-for-table).

## What it does not do

Subscriptions (use a [stream](stream.md)), Relay connections, batches of operations, stored queries, writes to related
rows inside one `input`, and tables outside the schema `main`. The [roadmap](../ROADMAP.md) says why.
[Compared with Strawberry on FastAPI](../fastapi-parity.md#graphql).

This is not graph analytics. For `MATCH` queries over a property graph see [DuckGQL](https://duckgql.com/).
