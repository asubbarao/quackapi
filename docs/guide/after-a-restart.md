# Keep your API after a restart

Routes, auth schemes, groups, streams and everything else you create with quackapi live in memory. Save them once and they are kept in your database file, next to your tables.

```sql
-- duckdb app.db
LOAD quackapi;

CREATE TABLE items AS SELECT 1 AS id, 'duck' AS name;
CREATE ROUTE items GET '/items' AS SELECT * FROM items;

FROM quackapi_save();
-- Saved 1 definition in app. Later CREATE and DROP statements update them
```

After a restart, one line serves the same API:

```sql
LOAD quackapi;
FROM quackapi_serve(8000, restore := true);
```

`restore := true` does nothing when the file has no saved definitions, so the same start command works the first time too.

After a save or a restore, every `CREATE`, `CREATE OR REPLACE`, `DROP` and change to an API key also updates the file. You do not have to save again. Between `BEGIN` and `COMMIT` the file waits for the `COMMIT`.

## The four functions

| Call | What it does |
|------|--------------|
| `FROM quackapi_save()` | Writes all current definitions to the file, and keeps them up to date from then on |
| `FROM quackapi_restore()` | Brings the saved definitions back without starting a server. Lists each one, with a `problem` when something stops it from working |
| `FROM quackapi_saved()` | Lists what is in the file. Nothing is registered and none of its SQL runs |
| `FROM quackapi_forget()` | Removes the saved definitions from the file |

Restore first, then create. `quackapi_restore()` refuses to mix the saved definitions with ones that this session already made, and `quackapi_save()` refuses to overwrite saved definitions that you have not restored. `quackapi_save(replace := true)` overwrites them on purpose.

## When your API is in a script

Many projects keep their routes in a file such as `app.sql` that runs at every start, and only the API keys are made while the server runs. Restore just those keys. A route that you deleted from the script, or a key that you replaced in it, is then gone after a restart:

```sql
LOAD quackapi;
FROM quackapi_restore(api_keys := ['customers']);   -- the keys of this scheme, with their usage

CREATE OR REPLACE AUTH customers AS API_KEY;
CREATE OR REPLACE AUTH ops AS API_KEY;
FROM quackapi_add_api_key('ops', getenv('OPS_KEY'), 'ops');
CREATE OR REPLACE ROUTE items GET '/items' REQUIRE customers AS SELECT * FROM items;

FROM quackapi_save();
FROM quackapi_serve(8000);
```

Give keys that the script adds a scheme of their own, like `ops` here, and leave it out of the list. The result then names it, and its old keys leave the file with the next change: keys of a restored scheme stay valid until you revoke them. A plain `quackapi_restore()` brings everything back that was ever saved and not dropped, also what the script no longer creates.

## Files from someone else

Saved definitions are SQL that runs when a request arrives. That is why `LOAD quackapi` never restores them, and why `quackapi_serve(8000)` without `restore := true` serves only what this session created. It prints a line when the file has saved definitions that are not in use.

Before you restore a file that you did not make, read it with `FROM quackapi_saved()`.

## Secrets

**Take secrets from the environment, and a restart needs no extra step:**

```sql
CREATE AUTH site AS JWT (SECRET getenv('JWT_SECRET'));
```

The file then holds the name `JWT_SECRET` and never the value. Each restore reads the variable again, for the secrets of [JWT schemes](auth.md#keep-the-secret-out-of-your-sql), [logins](auth.md#signing-in-from-a-browser) and [webhooks](webhooks.md). If it is not set by then, `quackapi_restore()` names it and everything that needs it is refused.

**A secret written in the statement is not saved.** A database file gets copied and shared, and the secret would let anyone who has it sign in as any user. After a restore the scheme exists and refuses every request, a login refuses every sign-in, and a webhook's messages are not sent, until you set the secret again:

```sql
LOAD quackapi;
FROM quackapi_restore();
CREATE OR REPLACE AUTH site AS JWT (SECRET 'your-secret');
FROM quackapi_serve(8000);
```

`CREATE OR REPLACE` replaces the whole scheme, so repeat every option that it had. A scheme that loses its `AUDIENCE` or
`ISSUER` accepts tokens meant for others, and one that loses its `TENANT_CLAIM` no longer keeps tenants apart.
`FROM quackapi_saved()` shows the options, also after a restore.

The headers that a [mount](from-fastapi.md) sends are secrets as well. A mount restored without them answers 503 until you create it again.

If only people you trust can read the file, `FROM quackapi_save(include_secrets := true)` stores those secrets in it as plain text, and a restart needs no extra step. The file remembers this choice. `FROM quackapi_save(include_secrets := false)` takes them out again, but change the secret too: a copy can remain in unused parts of the file.

**API keys are saved as SHA-256 hashes**, with their settings and their [usage](api-keys.md#after-a-restart). A long random key cannot be found from its hash. A short or guessable one can, so use random keys.

**SQL is saved as you wrote it.** If a route contains a password or a token as text, that text is in the file.

## When something is missing

- **A table or a view is gone.** The route comes back and its requests fail with the error, until the table exists again. `quackapi_restore()` names the route and the problem, and `quackapi_serve` prints it.
- **The database is read-only.** Restoring works. Later changes stay in memory.
- **The database is in memory.** There is no file, so `quackapi_save()` is an error. This includes a session that starts without a file and attaches one: open the file directly, as in `duckdb app.db`.
- **The file was saved by a newer quackapi.** If it uses something that this version does not know, nothing is restored and the error says what. A route could otherwise come back without its protection. Files from older versions restore normally.

What is not saved: options of `quackapi_serve`, settings, and extensions you loaded. Put those in your start script. Queued jobs were always in the file.

Folders from [`CREATE STATIC`](static-files.md) are saved as a path; the files are not in the database. Saved [hooks](hooks.md) run again when a server starts after a restore, as they would have before.

The definitions are in the table `_quackapi.definitions`, and what API keys used is in `_quackapi.api_key_usage`. Their layout can change between versions, so read them through `quackapi_saved()` and `quackapi_api_key_usage()`. What an [`OAUTH SERVER`](mcp-tools.md#who-has-access-and-ending-it) remembers is there too, in `oauth_clients` and `oauth_grants`, with or without `quackapi_save()`; `quackapi_forget()` leaves it.
