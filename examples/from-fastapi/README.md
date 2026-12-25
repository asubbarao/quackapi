# Example: a FastAPI app, and the same app in quackapi

[Conduit](https://docs.realworld.show) is the blogging API that many frameworks implement to show what they are like:
users, profiles, following, articles with slugs and tags, favorites, a feed and comments. It is here twice, with the
same 19 endpoints, the same tokens and the same answers:

| | FastAPI | quackapi |
|---|---|---|
| Where | [`original/`](original/app), with SQLAlchemy and SQLite | [`app.sql`](app.sql) and [`schema.sql`](schema.sql) |
| Lines | 767 | 656 |

If you know FastAPI, read the two next to each other: `app.sql` has the same order, and each part names what it
replaces. To put quackapi in front of a FastAPI app and move one route at a time, see
[the guide](../../docs/guide/from-fastapi.md).

## Run it

From this folder, with [DuckDB 2.0](https://duckdb.org/install):

```sh
duckdb -c "INSTALL quackapi FROM community"     # once
export CONDUIT_SECRET="$(openssl rand -hex 32)"
duckdb conduit.duckdb -f app.sql
```

It serves on <http://127.0.0.1:8000> until you press Ctrl-C, and refuses to start without a secret. In another terminal,
with [`jq`](https://jqlang.org) to take the token out of an answer:

```sh
curl http://127.0.0.1:8000/api/users -H 'Content-Type: application/json' -d '{"user":{"username":"ada","email":"ada@example.com","password":"analytical"}}'
# {"user":{"email":"ada@example.com","token":"…","username":"ada","bio":null,"image":null}}

TOKEN=$(curl http://127.0.0.1:8000/api/users/login -H 'Content-Type: application/json' -d '{"user":{"email":"ada@example.com","password":"analytical"}}' | jq -r .user.token)

curl http://127.0.0.1:8000/api/articles -H "Authorization: Token $TOKEN" -H 'Content-Type: application/json' -d '{"article":{"title":"How to train","description":"Ever wonder?","body":"Slowly.","tagList":["dragons"]}}'
# {"article":{"slug":"how-to-train","title":"How to train","description":"Ever wonder?","tagList":["dragons"],"createdAt":"…","updatedAt":"…","favorited":false,"favoritesCount":0,"author":{"username":"ada","bio":null,"image":null,"following":false},"body":"Slowly."}}

curl 'http://127.0.0.1:8000/api/articles?tag=dragons&limit=5'
# {"articles":[{"slug":"how-to-train",…}],"articlesCount":1}

curl http://127.0.0.1:8000/api/articles/nope
# {"errors":{"article":["not found"]}}
```

<http://127.0.0.1:8000/docs> has an Authorize button. Enter `Token` there, a space and the token.

The original runs in `original/`, with the same secret in its environment:

```sh
uv run --no-project --with-requirements requirements.txt uvicorn app.main:app --port 9000
```

[`test_example_from_fastapi.py`](../../test/python/test_example_from_fastapi.py) sends the same requests to both in CI and
compares every answer.

## What became what

| In `original/` | In `app.sql` |
|---|---|
| `APIRouter(prefix=…, tags=…)` | `CREATE GROUP` |
| `Depends(get_current_user)` | a table macro, `signed_in(header)`, in the first `LET` of a route |
| A Pydantic model for a request | a table macro: JSON in, one row of typed columns out, or a 422 |
| `response_model` | a macro that names the fields, such as `article_summary` |
| `Query(ge=1, le=100)` | `PARAM limit INTEGER DEFAULT 20 GE 1 LE 100` |
| `model_dump(exclude_unset=True)` | `coalesce(new.title, articles.title)` in the `UPDATE` |
| `raise HTTPException(404, {…})` | `quackapi_error(404, {…})` |
| `@app.exception_handler` | `CREATE ERROR HANDLER FOR ANY` |
| A session and `db.commit()` | the route's `$$ … $$`, which is one transaction |
| Tables `tags` and `article_tags` | a list column, `articles.tags` |
| `get_article_or_404` and other helpers | macros with the same names |

Two parts are longer than they would be in most ports, both because of Conduit:

- **`Authorization: Token …`.** With the usual `Bearer`, `REQUIRE session` on a route or group does all that
  `signed_in` does, and `$claims_sub` is the user.
- **Fields inside a wrapper.** Without `{"article": {…}}` around them, the fields are `PARAM`s with `MIN_LENGTH`,
  `PATTERN` and `DEFAULT`, and the macros for models go away.

## Differences that are left

The class `Explained` in the test checks both answers of each one.

1. **Other checks come before the token.** `/articles/feed?limit=0` without a token is a 401 in FastAPI and a 422 here,
   because `PARAM` and `BODY TYPE` are checked before the handler, and the handler reads the token. `REQUIRE` comes
   before both, so a port with `Bearer` tokens does not have this difference.
2. **Some messages have other words.** `?limit=x` says "Input should be a valid integer" without
   ", unable to parse string as an integer", and `{"user": null}` does not mention a dictionary. Status and field are
   the same.
3. **Whole numbers are strict.** FastAPI takes `limit=1.0`, `limit=1_0` and a space in front. Here they are a 422.
4. **A number beyond 64 bits** is a 422 here, and a 500 in the original.
5. **`HEAD` works** on every `GET` route. FastAPI answers 405.
6. **Two slashes in a row** count as one: `/api//tags` answers like `/api/tags`. FastAPI answers 404.
7. **Slugs of rare letters.** Accents go away in both. Python also splits signs such as `ﬁ` and `½` into plain letters,
   which DuckDB leaves out.
8. **`\s` in a pattern** means ASCII white space here and any white space in Pydantic, so an e-mail address with a
   no-break space gets through.

When two requests write the same thing at the same moment, such as two articles with one title, one of them can get a 409
under `errors.detail`, and works when it is sent again. In a port with `REQUIRE`, quackapi runs it again by itself; it does
not do so for a handler that calls `quackapi_verify_auth`. The original does not catch SQLite's error, so there it can be
a 500.

Don't port an app like this one to make it faster. DuckDB plans the statements of a `$$` handler again for every
request, which takes longer than running them when a request touches one row. DuckDB pays off when the queries are heavy:
reports, search and totals over many rows.

## Moving the real thing over

**Everything at once.** Stop the old app, copy its data, start the new one, with the secret that the FastAPI app uses:

```sh
CONDUIT_SQLITE=original/conduit.sqlite duckdb conduit.duckdb -f migrate.sql
duckdb conduit.duckdb -f app.sql
```

Passwords keep working, because the original stores Django's `pbkdf2_sha256` form, which quackapi reads. With the same
secret, people even stay signed in. Hashes from bcrypt or argon2 would need a new password from each person.

**One route at a time.** Keep the FastAPI app running on port 9000, read its database, and take over a route when it is
ready. All other requests go to the old app:

```sql
LOAD quackapi;
ATTACH 'original/conduit.sqlite' AS old (TYPE sqlite, READ_ONLY);

CREATE ROUTE list_tags GET '/api/tags' ENVELOPE object AS
SELECT coalesce(list(DISTINCT name ORDER BY name), []) AS tags
FROM old.tags JOIN old.article_tags ON tag_id = id;

CREATE MOUNT app AT '/' TO 'http://127.0.0.1:9000';
FROM quackapi_serve(8000);
```

**A list of what there is to port.** A running FastAPI app tells it itself:

```sql
SELECT upper(m.key) AS method, p.key AS path, m.value->>'$.parameters[*].name' AS params,
       m.value->>'$.requestBody.content."application/json".schema."$ref"' AS model
FROM read_json('http://127.0.0.1:9000/openapi.json', columns := {paths: 'JSON'}), json_each(paths) p, json_each(p.value) m;
```
