# Operating a running server

`quackapi_serve(8000, block := true)` keeps a process up under systemd or Docker, but then its shell is busy, and DuckDB
lets no second process open the database file. DuckDB's own `quack`
extension gives you a way in: it listens on a second port and runs the SQL you send it inside the server's process.

```sql
-- start.sql, run with: OPS_TOKEN=… duckdb app.db -f start.sql
INSTALL quack; LOAD quack;
LOAD quackapi;
FROM quack_serve('quack:127.0.0.1:8010', token := getenv('OPS_TOKEN'), disable_ssl := true);
FROM quackapi_serve(8000, restore := true, block := true);
```

`ops.sh` sends it a statement, from any other shell on the machine:

```sh
#!/bin/sh
# OPS_TOKEN=… ./ops.sh "SQL"
OPS_SQL="$1" duckdb -c "INSTALL quack" -c "LOAD quack" -c "
  FROM quack_query('quack:127.0.0.1:8010', getenv('OPS_SQL'), token := getenv('OPS_TOKEN'), disable_ssl := true)"
```

```sh
./ops.sh "CREATE OR REPLACE ROUTE hello GET '/hello' AS SELECT 'hi' AS text"
curl http://127.0.0.1:8000/hello
# hi
```

The new route answers at once. In a database with [saved definitions](after-a-restart.md) it is saved too.

**Whoever has the token can do everything the server can**: read and change every table, read its files, and make API
keys. Use a long random one (`openssl rand -hex 32`), and keep the address at `127.0.0.1`. The traffic is not encrypted
with `disable_ssl := true`, so from another machine go through `ssh`.

## What to send

| You want | SQL |
|---|---|
| To see what runs now, or stop it | `FROM quackapi_active_requests()`, `SELECT quackapi_cancel_request('…')` |
| Speed and errors per route | `FROM quackapi_route_stats()` ([monitoring](monitoring.md)) |
| To change a table, then see which routes broke | `ALTER TABLE …`, then `FROM quackapi_check()` ([guide](catch-breaking-changes.md)) |
| To replace a customer's key | `FROM quackapi_rotate_api_key('qk_…', grace := INTERVAL 1 DAY)` ([guide](api-keys.md)) |
| A copy of the database while it runs | `ATTACH 'backup.db' AS backup; COPY FROM DATABASE app TO backup; DETACH backup` |
| To stop the server | `FROM quackapi_stop(8000)`. The process ends with it |

Several statements can go in one call, separated by `;`. You see the rows of the last one.

The [admin page](admin-page.md) shows much of this in a browser, without any SQL. An endpoint that
[runs the SQL it is sent](sql-over-http.md) is another way in, but it is refused once the database has
[row policies](policies.md).
