# CREATE API FOR TABLE: a whole API from one table

One statement turns a table into documented HTTP endpoints: list, filter, sort, page and get rows. Add `WRITABLE`
and it also creates, replaces, updates and deletes them. Column types, `NOT NULL`, defaults and enums become the
validation and the [OpenAPI](openapi.md) description, so there is no model to write.

```sql
CREATE TABLE tasks (
  id INTEGER PRIMARY KEY,
  title VARCHAR NOT NULL,
  status VARCHAR DEFAULT 'open',
  due DATE
);

CREATE API FOR TABLE tasks WRITABLE;
SELECT * FROM quackapi_serve(8000);
```

| Request | Does | Answers |
|---------|------|---------|
| `GET /tasks` | list rows | 200, an array |
| `GET /tasks/1` | get one row | 200, or 404 |
| `POST /tasks` | create a row | 201 and the row |
| `PUT /tasks/1` | replace a row; columns left out go back to their default | 200 and the row, or 404 |
| `PATCH /tasks/1` | change only the columns sent | 200 and the row, or 404 |
| `DELETE /tasks/1` | delete a row | 204, or 404 |

```sh
curl -X POST localhost:8000/tasks -H 'Content-Type: application/json' -d '{"id": 1, "title": "Write docs"}'
# {"id":1,"title":"Write docs","status":"open","due":null}

curl -X PATCH localhost:8000/tasks/1 -H 'Content-Type: application/json' -d '{"status": "done"}'
# {"id":1,"title":"Write docs","status":"done","due":null}
```

## Read-only unless you ask

Without `WRITABLE` the statement makes the two `GET` routes only. There, get by key answers an array, and `200 []`
when no row has that key.

```sql
CREATE API FOR TABLE tasks;                                   -- read only
CREATE API FOR TABLE tasks WRITABLE;                          -- everything
CREATE API FOR TABLE tasks WRITABLE (CREATE, UPDATE);         -- reads, POST and PATCH
```

`WRITABLE` changes one row at a time, so its key must be the primary key or have a unique index of its own. A view
cannot be `WRITABLE`.

## Path, key, login and group

```sql
CREATE API FOR TABLE documents AT '/api/documents' KEY 'doc_id' WRITABLE REQUIRE keys;
CREATE API FOR TABLE documents GROUP v1 WRITABLE;
```

| Clause | Default | Meaning |
|--------|---------|---------|
| `AT '/path'` | `'/<table>'` | where the routes live |
| `KEY 'column'` | `'id'` | the column in `/tasks/:id`: letters, digits and underscores |
| `REQUIRE auth` | the group's, or none | every generated route needs this [login](auth.md) |
| `SCOPE 'x'` | none | every generated route needs this [scope](api-keys.md#scopes) |
| `READ SCOPE 'x'`, `WRITE SCOPE 'y'` | none | a scope for the routes that read, and one for those that write |
| `GROUP name` | none | adds the [group](groups.md)'s prefix, login and tags |

A table can have one generated API. For a second version next to it, make a view: `CREATE VIEW documents_v2 AS …;
CREATE API FOR TABLE documents_v2 AT '/documents' KEY 'doc_id' GROUP v2;`. A view does it for a table of an attached
database too: `CREATE VIEW artist AS FROM shop.artist; CREATE API FOR TABLE artist;`. An API on a view only reads.

A text key that is empty or holds a `/` cannot be used in a path. Such rows are only in the list.

**A `WRITABLE` API without `REQUIRE` or a group that has a login can be written to by anyone who can reach the
server.**

## Filters

Every column is a filter. All of them have to hold.

```
GET /tasks?status=open&due__lt=2027-01-01&title__contains=docs
```

| Parameter | Rows where the column |
|-----------|-----------------------|
| `col=x` or `col__eq=x` | equals x |
| `col__ne=x` | differs from x; `NULL` counts as different |
| `col__gt`, `col__gte`, `col__lt`, `col__lte` | is greater, at least, less, at most |
| `col__in=a,b,c` | is one of up to 100 values; a value cannot contain a comma |
| `col__contains=x`, `col__startswith=x` | text columns only; case matters, and `%` is an ordinary character |
| `col__icontains=x` | contains x in any case |
| `col__isnull=true` or `false` | is, or is not, `NULL` |

A column called `limit`, `offset`, `sort` or `after` is filtered with `__eq`, as in `limit__eq=5`. `BOOLEAN` and `ENUM`
columns cannot be compared with greater or less. List, struct, map, JSON, `UNION`, `BLOB`, `BIT`, `INTERVAL` and
`BIGNUM` columns take only `isnull`.

A parameter that is not a filter answers 422 and names it, so a misspelled filter does not quietly return every row.
Names are looked up among the table's columns and values are always bound, so neither can carry SQL.

## Sorting and paging

```
GET /tasks?sort=-due,title        newest due date first, then by title
GET /tasks?limit=50&offset=100    rows 101 to 150
GET /tasks?limit=50&after=150     the 50 rows after key 150
```

`limit` is 100 unless you say otherwise, and at most 1000. `NULL` sorts last, and the key breaks ties.

Prefer `after` for reading a whole table: pass the key of the last row you got. It neither skips nor repeats rows
when others are added or removed meanwhile, and later pages cost no more than the first. It follows the key's order,
so it works with no `sort`, with `sort=id` and with `sort=-id`. With another sort, use `offset`.

`after` needs a key that no two rows share. On a table whose key is not a primary key or unique it answers 422, because
it would skip rows. quackapi cannot tell for a view, so give a view a key without duplicates and without `NULL`s.

## Request bodies

A body is one JSON object with column names as keys. Every problem is reported at once, in the same shape as
[other routes](request-bodies.md):

```sh
curl -X POST localhost:8000/tasks -H 'Content-Type: application/json' -d '{"id": "x", "due": "soon", "colour": 1}'
```

```json
{"detail":[
  {"loc":["body","colour"],"msg":"Extra inputs are not permitted","type":"extra_forbidden"},
  {"loc":["body","id"],"msg":"Input should be a valid integer, unable to parse string as an integer","type":"int_parsing"},
  {"loc":["body","title"],"msg":"Field required","type":"missing"},
  {"loc":["body","due"],"msg":"Input should be a valid date or datetime, input is too short","type":"date_from_datetime_parsing"}
]}
```

- A column is required when it is `NOT NULL` or the key and has no default. `POST` can leave out a key with a default,
  such as `DEFAULT nextval('ids')`.
- The key cannot be changed. `PUT` and `PATCH` may repeat it in the body if it matches the path. A text key is matched
  letter for letter, also when its column has a collation such as `NOCASE`.
- Generated columns cannot be written.
- Values are stored as sent: numbers keep every digit, and text in a `JSON` column stays text, so `"123"` is stored as
  the string, not as a number. A value that the column cannot hold exactly is a 422: `1.255` for a `DECIMAL(10,2)`, or a
  time other than midnight for a `DATE`. A `TIMESTAMP` sent with an offset is stored in UTC.
- What a `GET` answers can be sent back in a `PUT`. The exceptions are a `UNION` column, written as `{"tag": value}`,
  a `BIGNUM` inside a list or struct, which DuckDB cannot read from JSON, and generated columns, which have to be left
  out.

| Answer | When |
|--------|------|
| 404 | no row has that key, or a policy hides it |
| 409 | a unique value is taken, a foreign key would break, or another request kept changing the same row |
| 422 | a wrong, missing or unknown field; a `CHECK` that fails |
| 403 | a policy denies the write |

Requests that change one row at the same time are retried until each has been applied, for up to five seconds. If you
also change that table with your own `UPDATE` statements, end them with `RETURNING`, because DuckDB can lose one of the two
updates when only one side does. If another table refers to this one, leave `RETURNING` out instead.
[More on this](routes-and-params.md#when-requests-write-at-the-same-time).

## Policies

[Row access and masking policies](policies.md) hold on every generated route, reads and writes:

- A filter or sort sees only what the caller may see, so it cannot be used to guess hidden rows or masked values.
- A row the caller cannot see answers 404 to `PUT`, `PATCH` and `DELETE`.
- A write that would make a row the caller cannot see answers 403.
- The answer to a write is masked. A caller who sees a masked value cannot overwrite it, by `PATCH` or by a `PUT`
  that leaves it out.
- `PUT`, `PATCH` and `DELETE` answer 404 to a caller who sees the key masked, whether or not the row exists.
- A table with a policy answers 403 to requests without a login.
- A write that fires a trigger which reads or writes a table with a policy answers 403, with or without a login.

A trigger that is `FOR EACH ROW` does not work with `WRITABLE`: DuckDB cannot return the written row from such a
table. `FOR EACH STATEMENT` triggers work.

## Rows that other tables refer to

`PATCH` and `PUT` work on a row that a foreign key points to. DuckDB carries out some updates as a delete and an
insert, though: those of a list column or of a column with an index. On such a row it refuses them, and the answer
is 409.

## Changing and removing it

```sql
CREATE OR REPLACE API FOR TABLE tasks;   -- back to read only: the write routes go away
DROP API FOR TABLE tasks;                -- removes every generated route
```

The routes are ordinary ones, called `tasks_list`, `tasks_get`, `tasks_create`, `tasks_replace`, `tasks_update` and
`tasks_delete`. They show in `quackapi_routes()`, and `DROP ROUTE` removes one. Columns are read from the table on
each request, so a column you add later is served and validated without making the API again.

## When to write a route instead

Use [`CREATE ROUTE`](routes-and-params.md) when one request must touch several rows or tables, or when the answer
should not look like the table. Both can share a path: make the table's API, then add your own routes beside it.
