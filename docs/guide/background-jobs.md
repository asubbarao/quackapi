# Long requests as background jobs: `ASYNC`

Some handlers take longer than a client should wait. With `ASYNC` the request answers `202` at once, the handler runs
in the background on quackapi's own [queue](queue.md), and the client fetches the result when it is ready.

```sql
CREATE TABLE sales AS SELECT i AS id, i % 5 AS region, i * 1.5 AS total FROM range(1000) t(i);

CREATE ROUTE report POST '/reports' ASYNC
  PARAM region INTEGER GE 0
AS SELECT region, sum(total) AS total FROM sales WHERE region = $region GROUP BY region;

FROM quackapi_serve(8000);
```

```sh
curl -X POST http://127.0.0.1:8000/reports -H 'Content-Type: application/json' -d '{"region": 2}'
# HTTP 202
# Location: /jobs/job_5f0c…
# {"job_id":"job_5f0c…","status":"queued","status_url":"/jobs/job_5f0c…"}

curl http://127.0.0.1:8000/jobs/job_5f0c…
# {"job_id":"job_5f0c…","route":"report","status":"done","attempts":1, …, "response_status":200,
#  "result_url":"/jobs/job_5f0c…/result","result":[{"region":2,"total":149850.0}]}
```

Sign-in, rate limits, middleware that runs before the handler, and parameter checks happen while the client waits. A
bad request is still a 401, 422 or 429, and stores nothing.

## Reading a job

| Request | Answer |
|---|---|
| `GET /jobs/<id>` | `status` is `queued`, `running`, `done` or `failed`. A finished job has `response_status` and `result_url`, and `result` when the answer is JSON and not too large. A failed one has `error` |
| `GET /jobs/<id>/result` | The handler's own answer, with its status, headers and body. 202 while the job is not finished |
| `DELETE /jobs/<id>` | Cancels the job, whether it waits or runs, and answers like `GET /jobs/<id>`. 409 when it has already ended |

`Retry-After: 1` is set while there is something to wait for. `error` is an object with `detail`, like the body of any
other error.

**Who may read and cancel it.** Only the caller that made the request: the same scheme and the same subject, or the same
credential when it names no subject. With [one database per tenant](auth.md#one-database-per-tenant) it must also be
the same tenant. Anyone else gets the same 404 as for a job that does not exist. On a public route there is no caller
to compare, so **anyone who has the id can read and cancel the job**. The id has 128 random bits, but it can end up in logs. Use
`REQUIRE` for anything private.

## Progress

A handler gets `$job_id`, and `$job_attempt`, which is 1 the first time. With them it can say how far it is:

```sql
CREATE ROUTE import POST '/import' ASYNC AS $$
  INSERT INTO items SELECT * FROM read_csv('part1.csv');
  SELECT quackapi_job_progress($job_id, 50, 'first file done');
  INSERT INTO items SELECT * FROM read_csv('part2.csv');
  SELECT count(*) AS items FROM items;
$$;
```

`GET /jobs/<id>` then has `"progress": 50.0` and `"message": "first file done"`. The handler is one transaction, whose
writes nobody sees until it ends; the progress is stored at once and stays even if the handler fails.

A client cannot set these two parameters, unless the route has a `PARAM` or a path parameter with that name.

## Starting a job from SQL

`quackapi_run_route` starts a job without a client, once for each row:

```sql
SELECT quackapi_run_route('report', json_object('region', id)) FROM regions;
-- {"job_id":"job_…","status":"queued","status_url":"/jobs/job_…"}
```

It skips `REQUIRE`, so no caller owns the job, and on a route with `REQUIRE` nobody can read it at `/jobs/<id>`. Pass the
claims to run it for somebody: `quackapi_run_route('report', '{"region": 2}', json_object('sub', $claims_sub))`. The job
is stored at once, even if the statement around it fails later. See [scheduled routes](scheduled-routes.md) for the rest.

## A job can run more than once

**Delivery is at least once, not exactly once.** Each case is worth knowing:

| What happens | What the job does |
|---|---|
| The handler finishes | Its answer is stored and the job marked done in one transaction |
| The process crashes or is killed | A database file keeps the job. It runs again when a server is up, once the lease of 30 seconds has run out |
| The server is stopped | Running handlers are interrupted and their jobs go back to the queue, which does not count as an attempt. If the process ends before that is written, the lease runs out instead. `quackapi_stop(wait := true)` waits for it |
| The handler writes, and the process dies before the job is marked done | **It runs again, and writes again.** The handler's writes are not in the transaction that marks the job done |
| The handler fails with a 5xx or a write conflict (409) | It runs again after 2, then 4 seconds. After 3 attempts the job is `failed` |
| The handler fails with another 4xx, or calls `quackapi_error` with one | The job is `failed` at once |
| The handler sets `response_status` itself | That is its answer, whatever the status, and the job is `done` |
| It takes longer than `timeout` | It is stopped, and the job is `failed` with 504 |
| A worker loses its lease | It is interrupted, and its answer is thrown away |
| The database of its tenant is not attached | It waits until the database is there |
| The disk is full, or something else keeps the answer from being stored | The worker keeps the job and tries to store the answer for 30 seconds. Then it marks the job `failed`. If not even that can be written, the job runs again later |

So a handler that writes should be safe to repeat: `INSERT OR IGNORE` with a key from the request, or an `UPDATE` that
sets a value rather than adds to one. If a job must never run twice, use a queue with `max_attempts=1`. It then runs
at most once, and a crash means that it does not finish.

An in-memory database loses its jobs with the process.

## Options

```sql
CREATE QUEUE reports WITH (max_attempts=5, visibility_timeout='1m');

CREATE ROUTE yearly POST '/reports/yearly'
  ASYNC (queue = reports, timeout = '2h', keep = '168h', priority = 5) …
```

| Option | Default | Meaning |
|---|---|---|
| `queue` | `async` | Decides attempts, delay between them, and the length of the lease. Made for you when it does not exist: 3 attempts, 30 seconds |
| `timeout` | `'1h'` | How long one attempt may run, up to 168 hours. Durations are in `s`, `m` or `h` |
| `keep` | `'24h'` | How long a finished job and its answer can be read |
| `priority` | `0` | Among the waiting jobs of one queue, the highest runs first, and among equals the oldest. Between queues there is no order |

The lease is renewed while the handler runs, so `visibility_timeout` does not limit how long it may take. It decides
how soon a job is picked up again after a crash.

## Workers

Each server has 2 job workers. `quackapi_serve(8000, job_workers := 8)`, or `SET quackapi_job_workers = 8`, changes
that; 64 is the most. With 0 the server accepts jobs and leaves them to others in the same process, and sends no
[webhooks](webhooks.md).

At most 10,000 jobs wait in a queue. Past that the route answers `503` with `Retry-After` and stores nothing.
`quackapi_serve(8000, max_queued_jobs := 500)`, or `SET quackapi_max_queued_jobs = 500`, changes it. Finished jobs do
not count, and stay for as long as `keep` says. A route that anyone can call should have a
[`RATE LIMIT`](../reference/ddl.md) too, so that one client cannot fill the queue for everyone.

One process at a time can open a database file, so every worker runs in that process, next to the requests. To spread
work over several machines, use a broker such as Redis or NATS.

## Stopping

Leaving the DuckDB shell, or opening another file in it, stops its servers first: running handlers are interrupted and
their jobs go back to the queue. With `block := true`, Ctrl-C and SIGTERM do the same.

In another program, such as Python, call `FROM quackapi_stop(wait := true)` before it exits. Exiting in the middle of a
job can crash the process. No data is lost, and the job runs again.

## Good to know

- The handler that runs is the route as it is **now**. If you replace the route, waiting jobs run the new SQL. If you
  drop it, they wait until a route with that name exists.
- A job made before the route got another `REQUIRE` fails instead of running.
- Row and masking policies are applied when the job runs, with the caller's claims from the request.
- `quackapi_cancel_request('job_…')` cancels a job for good, whether it waits, waits for another try, or runs. It is
  then `failed` with the error `Job cancelled`. What its handler had already committed elsewhere stays.
- `SELECT * FROM quackapi_async_jobs() WHERE status = 'failed'` lists the jobs that failed, with their id, route,
  subject, attempts and error. A request that runs in a [tenant's database](tenant-databases.md) gets a 403 for it.
- `ASYNC` cannot be combined with `stream := true`, `MCP TOOL`, or a route that runs its caller's SQL.
- To accept a repeated request once, add [`IDEMPOTENT`](idempotency.md). The repeat gets the same job id.
