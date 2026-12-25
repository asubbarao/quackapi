# Pages

`PAGINATE BY` answers a long list one page at a time. The handler is the whole list; quackapi cuts it.

```sql
CREATE TABLE books AS SELECT i AS id, 'Book ' || i AS title FROM range(1, 100001) t(i);

CREATE ROUTE books GET '/books' PAGINATE BY id LIMIT 2 MAX 100 AS
SELECT id, title FROM books;
```

```sh
curl -i 'http://127.0.0.1:8000/books'
# Link: <?after=MToy>; rel="next"
# [{"id":1,"title":"Book 1"},{"id":2,"title":"Book 2"}]

curl 'http://127.0.0.1:8000/books?after=MToy&limit=3'
# [{"id":3,"title":"Book 3"},{"id":4,"title":"Book 4"},{"id":5,"title":"Book 5"}]
```

The `Link` header is the address of the next page, with the other parameters of the request kept. On the last page there
is none. Treat `after` as a token: its form may change.

| Part | Meaning |
|------|---------|
| `BY id`, `BY created_at DESC, id DESC` | The order, by columns that the handler returns. `NULL`s come last |
| `LIMIT 50` | Rows when the request has no `limit`. Default 100 |
| `MAX 500` | The largest `limit` a request may ask for; more is a 422. Default 1,000 |

**End with a unique column**, such as the id. The next page starts after the last row's values, so two rows with the same
values could not be told apart. When that would lose a row, the answer is a 500 that says so.

This is keyset paging. A page far down the list costs no more than the first when the keys can be looked up, and rows
that are added or deleted while someone reads neither repeat nor hide others. `OFFSET` does neither.

- An `ORDER BY` in the handler has no effect. A `LIMIT` in it limits the whole list.
- The handler is one `SELECT`, not a `$$` handler of several statements. A check that has to come first goes in
  [`BEFORE` middleware](../MIDDLEWARE.md).
- `limit` and `after` appear in [the API description](openapi.md). The handler cannot use those two names itself.
- It works with every `FORMAT` but `binary` and `sse`, with [`CACHE`](cache.md) and with [row policies](policies.md).
- Keys can be numbers, text, dates, times, booleans and UUIDs.

List routes made by [`CREATE API FOR TABLE`](table-api.md#sorting-and-paging) have paging of their own.
