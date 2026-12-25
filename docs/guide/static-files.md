# Static files

`CREATE STATIC` serves the files of a folder under a path.

```sql
CREATE STATIC assets '/assets' FROM './static';
FROM quackapi_serve(8000);
```

```sh
# ./static/app.js is now
curl http://127.0.0.1:8000/assets/app.js
```

A folder's `index.html` answers for the folder. There are no directory listings. Routes and streams win over files, and
of two folders the longer path wins.

| Clause | Meaning |
|--------|---------|
| `REQUIRE site` | Only for callers who pass that [auth scheme](auth.md) |
| `SCOPE 'read'` | And whose [key or token](api-keys.md) has that scope |
| `GROUP admin` | Joins a [group](groups.md): its path prefix, sign-in, `cors` and [middleware](../MIDDLEWARE.md) |
| `WITH (fallback = true)` | For single-page apps, see below |
| `WITH (download = true)` | Browsers save the files under their names instead of showing them |
| `WITH (max_age = '1h')` | Browsers use their copy for an hour without asking. HTML pages are always checked |

`CREATE OR REPLACE STATIC` changes one, also while the server runs, `DROP STATIC assets` removes it and
`FROM quackapi_statics()` lists them.

## Single-page apps

React, Vue and similar apps have addresses that are not files, such as `/app/users/7`.

```sql
CREATE STATIC app '/app' FROM './dist' WITH (fallback = true);
```

When someone opens a page that is not a file, they get `404.html` with status 404 if the folder has one, or else
`index.html` with status 200. A missing script, style or picture is still a plain 404, because that is a mistake and not
an address.

## What the server does for you

- **Ranges.** `Range` requests get a 206, so videos can seek and downloads can resume. `If-Range` works with
  the date of `Last-Modified`, and with the `ETag` of a large file; that of a small one is weak, which `If-Range` may
  not use.
- **Copies.** Each file has an `ETag` and `Last-Modified`, and a browser whose copy is current gets a 304.
- **Compression** of text files, see [compression](compression.md).
- **Large files** are read while they are sent.

## What is never served

Anything outside the folder, also through `..` or a symbolic link that leads out of it. Files and folders whose name
starts with a dot, except `.well-known`. All of them answer the same 404 as a file that does not exist.

`CREATE STATIC` needs the right to read the folder, so it fails when `enable_external_access` is off.

## One folder at the root

`static_dir` does the same for one folder at `/`, for everything that is no route:

```sql
FROM quackapi_serve(8000, static_dir := './static');
```

`CREATE STATIC site '/' FROM './static'` is the same and takes the clauses above.
