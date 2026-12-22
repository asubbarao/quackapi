-- One statement that, for every tenant row, writes a file, changes its permissions, runs Python on it
-- and calls an HTTP API. Each stage is built from the receipts of the stage before it.
-- Run:  TICKETS_API_KEY=... APP_DIR=$PWD duckdb -bail < selfdispatch.sql   (with app.sql serving on :8000)
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm WITH PREFIX 'https://duckdb-extensions.query.farm';
INSTALL quackapi FROM community;
LOAD quackapi;
INSTALL shellfs FROM query_farm;
LOAD shellfs FROM query_farm;
CREATE MACRO quote_literal(s) AS chr(39) || replace(s, chr(39), chr(39) || chr(39)) || chr(39);
CREATE TABLE tenants AS SELECT * FROM (VALUES ('acme', 'high'), ('globex', 'low'), ('initech', 'urgent')) t(tenant, priority);

WITH plan AS (
    SELECT *, getenv('APP_DIR') || '/' || tenant || '.csv' AS path FROM tenants
), written AS (      -- files: one CSV per tenant
    SELECT *, quackapi_selfdispatch(format(
        'COPY (SELECT i AS id, {} AS tenant FROM range(5) r(i)) TO {} (HEADER)',
        quote_literal(tenant), quote_literal(path))) AS wrote
    FROM plan
), locked AS (       -- shell: chmod the file, read its mode back, count its lines with Python
    SELECT *, quackapi_selfdispatch(format(
        'SELECT list(line) AS lines FROM read_csv({}, header := false, columns := {{''line'': ''VARCHAR''}})',
        quote_literal('chmod 600 ' || path || ' && stat -c %a ' || path ||
                      ' && python3 -c "import sys; print(len(open(sys.argv[1]).readlines()))" ' || path || ' |'))) AS ran
    FROM written WHERE wrote.status = 200
), called AS (       -- network: start an export on the tickets API for this tenant's priority
    SELECT *, quackapi_selfdispatch(format(
        'SELECT status, body FROM quackapi_post({}, {}, {}, MAP {{{}: {}}})',
        quote_literal('http://127.0.0.1:8000/exports'), quote_literal(json_object('priority', priority)::VARCHAR),
        quote_literal('application/json'), quote_literal('X-API-Key'), quote_literal(getenv('TICKETS_API_KEY')))) AS api
    FROM locked
)
SELECT tenant,
       wrote.status AS write_status,
       ran.rows[1].lines::VARCHAR[] AS mode_and_line_count,
       api.rows[1].status::INTEGER AS api_status,
       api.rows[1].body::VARCHAR AS api_body
FROM called ORDER BY tenant;
