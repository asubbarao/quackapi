# SQL when a server starts and stops

`CREATE HOOK` runs a statement each time a server starts or stops, like FastAPI's `lifespan`.

```sql
CREATE HOOK rates ON START AS
  CREATE OR REPLACE TABLE rates AS FROM 'rates.csv';

CREATE HOOK announce ON START AS
  INSERT INTO server_log VALUES (now(), 'up at ' || $url);

CREATE HOOK goodbye ON STOP AS
  INSERT INTO server_log VALUES (now(), 'down');
```

- `ON START` hooks run in the order they were created, before the server accepts a request. If one fails, the server does
  not start and `quackapi_serve` reports the error.
- `ON STOP` hooks run after the last request has been answered, the newest first. If one fails, the error goes to stderr
  and the others still run.
- `$host`, `$port` and `$url` are the server's. Each hook is one statement; create another for the next one.
- `FROM quackapi_hooks()` lists them, and `DROP HOOK rates` removes one. They are [kept after a
  restart](after-a-restart.md) like routes.

`ON STOP` hooks run for `quackapi_stop`, and for Ctrl-C or a `SIGTERM` when the server was started with
`block := true`. They do not run when the process is killed, or when the database is closed with a server still running.

## How long a stop may take

A server that stops takes no new requests and answers those it is working on, however long that takes. Set a limit
when something else is waiting, such as a container that is killed after 10 seconds:

```sql
FROM quackapi_serve(8000, block := true, drain_timeout_sec := 8);
```

After that time the requests that are left are cancelled and answered with a 503. Then the hooks run. A client that is
still sending its request body gets that long to finish, or `read_timeout_sec` when there is no limit.
