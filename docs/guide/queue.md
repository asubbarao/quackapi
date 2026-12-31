# CREATE QUEUE — background jobs without Redis

Jobs live in an ordinary DuckDB table: **`quackapi_jobs`**. No external broker. Enqueue from a route, drain with a worker route (or scheduled SQL).

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

To run a slow route in the background you don't need a queue of your own: see [`ASYNC` routes](background-jobs.md),
which run on this one. If a job is SQL, let the queue [run it](#queues-that-run-sql). The rest of this page is for jobs that
you claim and finish with your own SQL.

---

## Create a queue

```sql
CREATE QUEUE default WITH (
  max_attempts=3,
  visibility_timeout='30s',
  backoff_base_seconds=2
);
```

| Option | Default | Meaning |
|--------|---------|---------|
| `max_attempts` | 3 | After this many claims, nack → `dead` |
| `visibility_timeout` | 30s | Lease length while `running` (`'30s'`, `'5m'`, or bare seconds) |
| `backoff_base_seconds` | 2 | Nack delay ≈ base^attempts (`0` = immediate) |
| `keep` | for good | How long `done` and `dead` jobs stay in the table, for example `'168h'`. A running server deletes older ones every minute. [`ASYNC`](background-jobs.md) jobs follow their route's `keep` instead, and [webhook messages](webhooks.md) go after 7 days unless their queue says otherwise |

```sql
SELECT name, depth, in_flight, dead,
       max_attempts, visibility_timeout_sec, backoff_base_sec
FROM quackapi_queues();
```

---

## HTTP: enqueue + drain worker

```sql
CREATE QUEUE default WITH (max_attempts=3, visibility_timeout='30s');

CREATE ROUTE enqueue POST '/jobs' STATUS 201
  PARAM payload VARCHAR
  AS
SELECT quackapi_enqueue('default', $payload::VARCHAR) AS job_id;

-- Worker tick: claim up to 10 jobs and ack each in one SELECT
CREATE ROUTE drain POST '/drain' AS
SELECT id AS job_id,
       'processed:' || payload AS result,
       quackapi_ack('default', id, delivery_generation) AS acked
FROM quackapi_dequeue('default', 10);

CREATE ROUTE results GET '/results' AS
SELECT id AS job_id, payload, status
FROM quackapi_jobs
WHERE status = 'done'
ORDER BY id;

CREATE ROUTE stats GET '/stats' AS
SELECT name, depth, in_flight, dead FROM quackapi_queues();
```

Live run:

```sh
curl -X POST http://127.0.0.1:8000/jobs \
  -H 'Content-Type: application/json' \
  -d '{"payload":"{\"task\":\"email\"}"}'
# [{"job_id":1}]
# HTTP 201

curl http://127.0.0.1:8000/stats
# [{"name":"default","depth":1,"in_flight":0,"dead":0}]

# httplib wants a body on POST — send empty JSON
curl -X POST http://127.0.0.1:8000/drain \
  -H 'Content-Type: application/json' -d '{}'
# [{"job_id":1,"result":"processed:{\"task\":\"email\"}","acked":true}]

curl http://127.0.0.1:8000/results
# [{"job_id":1,"payload":"{\"task\":\"email\"}","status":"done"}]
```

---

**`quackapi_ack` commits at once, on its own connection.** `/drain` above only reads, so that is fine. In a handler that
also writes, the write can fail after the ack, and the job is `done` although its work was undone. Then claim the job in
one request, and in the next one finish it with an `UPDATE` in the same `$$` handler as the writes:

```sql
CREATE ROUTE claim POST '/claim' AS
SELECT id, delivery_generation, payload FROM quackapi_dequeue('default', 1);

CREATE ROUTE finish POST '/finish' PARAM id BIGINT PARAM delivery_generation BIGINT AS $$
  LET held AS UPDATE quackapi_jobs SET status = 'done', updated_at = make_timestamp(epoch_us(now()))
    WHERE id = $id AND delivery_generation = $delivery_generation AND status = 'running' RETURNING id;
  INSERT INTO sent SELECT id FROM held;
  SELECT count(*) = 1 AS finished FROM held;
$$;
```

Both happen or neither. When the lease has gone to another worker, `held` is empty and nothing is written. An
[`ASYNC` route](background-jobs.md) does all of this for you, except that its writes can happen twice.

---

## SQL API (no HTTP)

```sql
SELECT quackapi_enqueue('default', '{"task":"send_email"}');
-- → job_id (BIGINT)

SELECT id, payload, status, attempts
FROM quackapi_dequeue('default', 10);
-- claims: status=running, attempts++, visibility lease

SELECT quackapi_ack('default', 1, 1);
-- true if job was running with delivery_generation 1

SELECT quackapi_nack('default', 1, 1, true, 'try_again');
-- 'pending' (retry) or 'dead' at max_attempts

SELECT quackapi_nack('default', 1, 1, false, 'no_retry');
-- straight to 'dead'

SELECT quackapi_renew('default', 1, 1);
-- true if the active lease was renewed
```

Payload is stored as **VARCHAR** (JSON text). You may also pass `JSON` when the json extension is loaded.

Per-job max attempts override, and a priority:

```sql
SELECT quackapi_enqueue('default', '{"z":1}', 1);
SELECT quackapi_enqueue('default', '{"urgent":true}', NULL, 9);   -- NULL: as the queue says
```

`quackapi_dequeue` hands out the job with the highest priority first, and among equals the oldest. The default is 0, and
a priority can be negative. It never interrupts a job that is running, and jobs of low priority wait for as long as
there are others. `UPDATE quackapi_jobs SET priority = …` changes it for a job that waits.

---

## What each call does

| Call | Effect |
|----|----------|
| `quackapi_enqueue` | Adds a `pending` job, visible now |
| `quackapi_dequeue` | Claims jobs: `running`, `attempts` and `delivery_generation` go up by one, and the lease starts |
| `quackapi_ack` | Marks the job `done`. `false` means that the lease ran out, or the job was already finished or given to another worker |
| `quackapi_nack` | Back to `pending` after a delay, or `dead` at `max_attempts`. `stale` means that this worker no longer holds the job |
| `quackapi_nack` with `requeue` false | `dead` immediately |
| `quackapi_renew` | Starts the lease again. `false` once it has run out |

A job whose lease runs out can be claimed again, or becomes `dead` if that was its last attempt.

**Why `delivery_generation`:** each claim of a job gets a new number. A worker passes back the number it was given,
so a worker that was too slow cannot finish or retry a job that another worker has since claimed.

**What survives a restart:** jobs do, because `quackapi_jobs` is an ordinary table in your `.db` file. The queue's
options do too once you [save them](after-a-restart.md). Otherwise run `CREATE QUEUE` again at each start.

DuckDB lets one process write to a file, so all workers must run in that process. To spread work over several
machines, use a broker such as Redis or NATS.

---

## Queues that run SQL

```sql
CREATE QUEUE nightly WITH (run = 'sql', at_once = 10, lane = 'crm', timeout = '5m');
SELECT quackapi_enqueue('nightly', 'INSERT INTO totals SELECT sum(amount) FROM orders');
```

While a server is running, it runs each payload like
[`quackapi_selfdispatch`](self-dispatch.md) does, and finishes or retries the job. Without a server, jobs wait.

| Option | Default | Meaning |
|--------|---------|---------|
| `run = 'sql'` | | The payload is SQL and quackapi runs it |
| `at_once` | 4 | How many jobs run at the same time, 1 to 256, over all servers of the process |
| `lane` | none | The [lane](self-dispatch.md#lanes-how-much-at-once) that every job goes through |
| `timeout` | `'1h'` | Time limit of one run |
| `keep` | `'168h'` | How long finished jobs and the rows of their runs stay |

```sql
-- In order: jobs with the same key never run at the same time, and the older one goes first.
SELECT quackapi_enqueue('nightly', 'CALL rebuild()', key := 'customer 7');
-- Not before this time.
SELECT quackapi_enqueue('nightly', 'CHECKPOINT', run_at := now() + INTERVAL 1 HOUR);
-- What ran: one row for each attempt.
SELECT job_id, attempt, started_at, elapsed_ms, status, error, answer FROM quackapi_queue_runs('nightly');
```

- The SQL can use `$job_id` and `$attempt`.
- A job that fails is tried again after the queue's backoff, up to `max_attempts`. SQL that cannot succeed, such as a
  syntax error or a missing column, is `dead` at once.
- **A job can run more than once**, for example when the process ends in the middle. Write it so that a repeat does no
  harm, or use `$job_id` to recognise one.
- A job that waits for a retry or for its `run_at` holds back the later jobs of its `key`.
- **Whoever can add a job can run any SQL.** Never enqueue text from a request; put its values into a table, or use an
  [`ASYNC` route](background-jobs.md). A tenant cannot add to such a queue. While a row or masking policy is bound, jobs
  wait, because policies cannot be applied to arbitrary SQL.
- `CREATE OR REPLACE QUEUE … WITH (run = 'sql')` on an ordinary queue runs the payloads that already wait in it.
- Expect about a hundred small jobs a second. Put many small statements into one job.

---

## Worker options

quackapi's own workers run [`ASYNC` routes](background-jobs.md), send [webhooks](webhooks.md) and run the jobs of
[SQL queues](#queues-that-run-sql). In any other queue, something else has to claim the jobs that you enqueue.

1. **An endpoint**, as `/drain` above, called by cron or another process.
2. **A schedule inside DuckDB**, with the `cronjob` extension from
   [Query.Farm's repository](install.md#extensions-that-quackapi-can-use):

   ```sql
   INSTALL cronjob FROM query_farm;
   LOAD cronjob FROM query_farm;

   SELECT cron($$
     SELECT quackapi_ack('default', id, delivery_generation)
     FROM quackapi_dequeue('default', 1)
   $$, '*/1 * * * * *');
   ```

3. **By hand** in the DuckDB shell while you develop.

---

## Drop

```sql
DROP QUEUE default;
-- registry entry removed; quackapi_jobs rows for that queue remain on disk
```

---

## Enqueue in the caller's transaction

`quackapi_enqueue` uses a separate connection and commits independently. To
atomically write an application row and a job, create the queue first, then
insert the job into its durable table inside the same transaction:

```sql
CREATE QUEUE default;
BEGIN TRANSACTION;
INSERT INTO orders VALUES (42, 'new');
INSERT INTO quackapi_jobs
  (id, queue, payload, status, attempts, max_attempts, visible_at, created_at, updated_at)
VALUES
  (nextval('quackapi_job_seq'), 'default', '{"order_id":42}', 'pending', 0, 3,
   make_timestamp(epoch_us(now())), make_timestamp(epoch_us(now())), make_timestamp(epoch_us(now())));
COMMIT;
```

All times in `quackapi_jobs` are UTC, whatever the session's time zone. `make_timestamp(epoch_us(now()))` is the current
time in UTC, and `now()::TIMESTAMP` is not. Use the queue's configured `max_attempts` for the inserted row. A rollback
removes both rows, though sequence IDs may have gaps. The queue must already
exist and the caller must use the durable job schema shown above; unlike
`quackapi_enqueue`, this direct insert does not validate the queue name.

---

## Next

- [CREATE STREAM](stream.md) — push events while jobs run
- [Upgrading to 0.2.0](../MIGRATION.md) — `quackapi_ack` and `quackapi_nack` now need the delivery generation
