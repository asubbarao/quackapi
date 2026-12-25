# Scheduled routes

`SCHEDULE` on a route says when it should also run by itself:

```sql
CREATE ROUTE refresh POST '/jobs/refresh' SCHEDULE '0 */5 * * * *' AS
  SELECT now()::VARCHAR AS refreshed_at;
```

The six fields are second, minute, hour, day of month, month and day of week.

**quackapi only stores the schedule.** The `cronjob` extension, from
[Query.Farm's repository](install.md#extensions-that-quackapi-can-use), does the timing. A scheduled route cannot
have path parameters such as `:id`, and a group cannot have a schedule.

At application startup, load `cronjob` and register each scheduled route with
its own `cron()` statement. `quackapi_run_route` runs the route by its name inside
the process, so no HTTP listener or external request is needed:

```sql
INSTALL cronjob FROM query_farm;
LOAD cronjob FROM query_farm;

-- one statement per route
SELECT cron('SELECT quackapi_run_route(''refresh'')', '0 */5 * * * *');
```

When the route answers 4xx or 5xx, `quackapi_run_route` fails with that answer, so
`FROM cron_job_history() WHERE NOT success` shows the runs that failed. (`quackapi_request` returns a row whatever the
status is, and such a run would count as a success.)

**Routes with `REQUIRE`.** `quackapi_run_route` needs no sign-in and no scope, and rate limits do not count it, so the
route can be closed to everyone outside. Everything else applies, including middleware. Nobody is signed in: `$claims_…`
is `NULL`, and a table with a row or masking policy answers 403. To run as somebody, pass claims as the third argument:

```sql
SELECT quackapi_run_route('refresh', '{"day": "2026-01-31"}', '{"sub": "cron", "role": "admin"}');
```

The second argument has the parameters by name: path, query and body. It is `NULL` or `'{}'` when there are none.
Whoever may run SQL of their own in your database can call this function, so never build its arguments from a request
without thinking about what that caller may do.

**Slow jobs delay the others.** `cronjob` runs its jobs one after another. Make a slow route
[`ASYNC`](background-jobs.md): then the schedule only starts it. A run that fails later is in `quackapi_async_jobs()` and
not in `cron_job_history()`.

Register one route per `cron()` call. With the `cronjob` extension on DuckDB
1.5.x, a single `SELECT cron(query, schedule) FROM quackapi_routes() WHERE
schedule IS NOT NULL` over several rows registers every job with the **first
row's schedule**, so generate the statements from `quackapi_routes()` and run
them one at a time (self-dispatch):

```sql
SELECT 'SELECT cron(' || chr(39) || 'SELECT quackapi_run_route('
    || chr(39) || chr(39) || name || chr(39) || chr(39) || ')' || chr(39)
    || ', ' || chr(39) || schedule || chr(39) || ');' AS statement
FROM quackapi_routes()
WHERE schedule IS NOT NULL;
```

The optional `test/sql/quackapi_schedule_cronjob.test` SQLLogic case asserts
a single-route registration with Query.Farm's native `cronjob` build when
`QUACKAPI_NETWORK_TESTS=1`.
