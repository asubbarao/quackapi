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
its own `cron()` statement. `quackapi_request` executes the route handler
in-process, so no HTTP listener or external request is needed:

```sql
INSTALL cronjob FROM query_farm;
LOAD cronjob FROM query_farm;

-- one statement per route
SELECT cron('SELECT * FROM quackapi_request(''POST'', ''/jobs/refresh'')', '0 */5 * * * *');
```

Register one route per `cron()` call. With the `cronjob` extension on DuckDB
1.5.x, a single `SELECT cron(query, schedule) FROM quackapi_routes() WHERE
schedule IS NOT NULL` over several rows registers every job with the **first
row's schedule**, so generate the statements from `quackapi_routes()` and run
them one at a time (self-dispatch):

```sql
SELECT 'SELECT cron(' || chr(39) || 'SELECT * FROM quackapi_request('
    || chr(39) || chr(39) || method || chr(39) || chr(39) || ', '
    || chr(39) || chr(39) || pattern || chr(39) || chr(39) || ')' || chr(39)
    || ', ' || chr(39) || schedule || chr(39) || ');' AS statement
FROM quackapi_routes()
WHERE schedule IS NOT NULL;
```

The optional `test/sql/quackapi_schedule_cronjob.test` SQLLogic case asserts
a single-route registration with Query.Farm's native `cronjob` build when
`QUACKAPI_NETWORK_TESTS=1`.
