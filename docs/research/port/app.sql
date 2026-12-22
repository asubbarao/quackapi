-- The tickets service on Quack API: one DuckDB process is the database and the HTTP server.
-- Run:  TICKETS_API_KEY=... APP_DIR=$PWD duckdb -bail tickets.db < app.sql
-- Query.Farm serves shellfs and cronjob for DuckDB 2.0. The community quackapi file is an older
-- build without quackapi_selfdispatch, so this takes the author's signed build (see duckstack).
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm WITH PREFIX 'https://duckdb-extensions.query.farm';
CREATE EXTENSION REPOSITORY IF NOT EXISTS asubbarao
WITH PREFIX 'https://raw.githubusercontent.com/asubbarao/duckdb-extensions/main'
USING PUBLIC KEY 'MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsWC1dlQOA5BOjD5huDiGMusvmKpmvV6U8pnAfB5rSY2Gm62p39kziyJIc5fgyZLqrSV05CB9i7jpvVjkOo0EbCD+iRG6RLRHAzXZvq2gc1ukW+8NKLExAkmBBbKUr0SIXDHkmOeCJMcvmHYr+oZq9+U0E7GZrHUemVN0qn3O+oOcxJo2PYbcH6CvFNi4jIVCrYlkoY0fm7F1Z4yqtSkeSF4I4eQTpHd7hrBUWtxynpQc3Msw67tcneynzXNZswfqVDpc+2kIvZDzdap7y56IilUgR2NNpJEY/RnSUnfHqMev7fDpycZrD+F5fPcvgH7C/D3payXpdynAtG+ScrJF8QIDAQAB';
INSTALL quackapi FROM asubbarao;
LOAD quackapi FROM asubbarao;
INSTALL shellfs FROM query_farm;
LOAD shellfs FROM query_farm;
INSTALL cronjob FROM query_farm;
LOAD cronjob FROM query_farm;

-- Schema. The enums and column types below are the only place the request types are written.
CREATE TYPE IF NOT EXISTS priority AS ENUM ('low', 'normal', 'high');
CREATE TYPE IF NOT EXISTS ticket_status AS ENUM ('open', 'in_progress', 'closed');
CREATE SEQUENCE IF NOT EXISTS ticket_id;
CREATE TABLE IF NOT EXISTS tickets (
    id BIGINT PRIMARY KEY DEFAULT nextval('ticket_id'),
    title VARCHAR NOT NULL,
    priority priority NOT NULL DEFAULT 'normal',
    status ticket_status NOT NULL DEFAULT 'open',
    tags VARCHAR[] NOT NULL DEFAULT [],
    estimate_hours DOUBLE,
    created_by VARCHAR NOT NULL,
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS export_results (id BIGINT PRIMARY KEY, result JSON, finished_at TIMESTAMPTZ);
CREATE TABLE IF NOT EXISTS audit (
    logged_at TIMESTAMPTZ, request_id VARCHAR, who VARCHAR, method VARCHAR, path VARCHAR, status INTEGER, ms DOUBLE
);

-- Auth: every route names the scheme it requires.
CREATE AUTH staff AS API_KEY;
SELECT * FROM quackapi_add_api_key('staff', getenv('TICKETS_API_KEY'), 'alice');

-- Request id on every response, one audit row per request.
CREATE MIDDLEWARE request_id BEFORE AS
SELECT true AS allow, NULL::INTEGER AS status, NULL::VARCHAR AS body,
       'X-Request-Id' AS header_name, $request_id AS header_value;
CREATE MIDDLEWARE audit_log AFTER AS
INSERT INTO audit VALUES (now(), $request_id, $auth_subject, $method, $path, $status, $elapsed_ms)
RETURNING true AS allow, NULL::INTEGER AS status, NULL::VARCHAR AS body;

-- CRUD. $priority, $status and $tags take their types from the columns they are written to.
CREATE ROUTE ticket_create POST '/tickets' REQUIRE staff STATUS 201 ENVELOPE object
    PARAM title VARCHAR MIN_LENGTH 3 MAX_LENGTH 120
    PARAM priority DEFAULT 'normal'
    PARAM tags DEFAULT '[]'
    PARAM estimate_hours DOUBLE DEFAULT NULL GT 0 LE 1000
AS
INSERT INTO tickets (title, priority, tags, estimate_hours, created_by)
VALUES ($title, $priority, $tags, $estimate_hours, $claims_sub)
RETURNING *;

CREATE ROUTE ticket_list GET '/tickets' REQUIRE staff
    PARAM status VARCHAR DEFAULT NULL
    PARAM limit INTEGER DEFAULT 20 GE 1 LE 100
    PARAM offset INTEGER DEFAULT 0 GE 0
AS
SELECT * FROM tickets
WHERE $status IS NULL OR status = $status::ticket_status
ORDER BY id LIMIT $limit OFFSET $offset;

CREATE ROUTE ticket_get GET '/tickets/:id' REQUIRE staff ENVELOPE object EMPTY STATUS 404 AS
SELECT * FROM tickets WHERE id = $id::BIGINT;

CREATE ROUTE ticket_patch PATCH '/tickets/:id' REQUIRE staff ENVELOPE object EMPTY STATUS 404
    PARAM status DEFAULT NULL
    PARAM priority DEFAULT NULL
AS
UPDATE tickets
SET status = coalesce($status, status), priority = coalesce($priority, priority), updated_at = now()
WHERE id = $id::BIGINT
RETURNING *;

CREATE ROUTE ticket_delete DELETE '/tickets/:id' REQUIRE staff STATUS 204 EMPTY STATUS 404 AS
DELETE FROM tickets WHERE id = $id::BIGINT RETURNING id;

-- Async job: enqueue answers 202 at once, a cron worker drains the queue every second.
-- cron() takes its arguments from a VALUES row: with constants it registers the job twice.
CREATE QUEUE exports WITH (max_attempts = 3, visibility_timeout = '30s');

CREATE ROUTE export_start POST '/exports' REQUIRE staff STATUS 202 ENVELOPE object
    PARAM priority DEFAULT 'normal'
AS
SELECT quackapi_enqueue('exports', json_object('priority', $priority::priority)) AS id, 'pending' AS status;

CREATE ROUTE export_get GET '/exports/:id' REQUIRE staff ENVELOPE object EMPTY STATUS 404 AS
SELECT j.id, j.status, r.result::VARIANT AS result
FROM quackapi_jobs j LEFT JOIN export_results r USING (id)
WHERE j.queue = 'exports' AND j.id = $id::BIGINT;

SELECT cron(job.body, job.schedule) FROM (VALUES ($$
    INSERT INTO export_results
    SELECT j.id,
           (SELECT json_object('tickets', count(*), 'hours', coalesce(sum(estimate_hours), 0))
            FROM tickets t WHERE t.priority::VARCHAR = j.payload::JSON ->> 'priority'),
           now()
    FROM quackapi_dequeue('exports', 10) j
    WHERE quackapi_ack('exports', j.id, j.delivery_generation)
$$, '* * * * * *')) job(body, schedule);

-- Cron: close tickets nobody touched for 30 days, every five minutes.
SELECT cron(job.body, job.schedule) FROM (VALUES ($$
    UPDATE tickets SET status = 'closed', updated_at = now()
    WHERE status <> 'closed' AND updated_at < now() - INTERVAL 30 DAY
$$, '0 */5 * * * *')) job(body, schedule);

-- A route that leaves SQL: shellfs runs Python and reads its stdout back as a typed row.
CREATE ROUTE ticket_classify POST '/tickets/:id/classify' REQUIRE staff ENVELOPE object EMPTY STATUS 404 AS
SELECT t.id, t.run.rows[1].label::VARCHAR AS label, t.run.rows[1].words::INTEGER AS words
FROM (
    SELECT id, quackapi_selfdispatch(format(
        'FROM read_json(''python3 {}/classify.py {} |'')', getenv('APP_DIR'), to_base64(title::BLOB)
    )) AS run
    FROM tickets WHERE id = $id::BIGINT
) t;

SELECT * FROM quackapi_serve(8000, block := true);
