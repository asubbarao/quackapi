-- Writes quackapi's routes from the FastAPI app, so both sides have the same routes by construction: generated_duckdb.sql and
-- generated_postgres.sql. Run it after changing fastapi_app.py or quackapi_handlers.sql, which holds the SQL of each route.
-- quack_from_routes and quack_from_models read the routes and the Pydantic models; read_ast (sitting_duck) reads the function signatures.
CREATE OR REPLACE TABLE generated AS
WITH ast AS (
    FROM read_ast('fastapi_app.py', 'python', peek := 'full')
), routes AS (                                  -- a route defined once per backend counts once
    SELECT DISTINCT ON (method, path) r.*, fn.node_id AS function_id, fn.peek AS source,
           regexp_extract(source, 'HTTPException\((\d+), "([^"]*)"\)', ['status', 'detail']) AS missing
    FROM quack_from_routes('fastapi', 'fastapi_app.py') r
    JOIN ast fn ON fn.type = 'function_definition' AND fn.name = r.handler_name AND fn.start_line BETWEEN r.start_line AND r.start_line + 3
    ORDER BY method, path, r.start_line
), signatures AS (                              -- the parameters of each function: path, query, a body model or a file
    SELECT r.handler_name, p.sibling_index AS position, p.name, t.peek AS python_type, d.peek AS default_value,
           contains(r.path, concat('{', p.name, '}')) AS in_path
    FROM routes r
    JOIN ast list ON list.parent_id = r.function_id AND list.type = 'parameters'
    JOIN ast p ON p.parent_id = list.node_id AND p.type IN ('typed_parameter', 'typed_default_parameter')
    JOIN ast t ON t.parent_id = p.node_id AND t.type = 'type'
    LEFT JOIN ast d ON d.parent_id = p.node_id AND p.type = 'typed_default_parameter' AND d.sibling_index = 4
), inputs AS (                                  -- a body model stands for its fields
    SELECT handler_name, [position, field_line] AS position, field_name AS name, field_type AS python_type, NULL AS default_value, default_expr AS limits
    FROM signatures JOIN quack_from_models('fastapi', 'fastapi_app.py') ON model_name = python_type
    UNION ALL BY NAME
    SELECT handler_name, [position, 0] AS position, name, python_type, default_value, python_type AS limits
    FROM signatures ANTI JOIN quack_from_models('fastapi', 'fastapi_app.py') ON model_name = python_type
    WHERE NOT in_path
), type_names AS (
    SELECT UNNEST([{python: 'int', duckdb: 'BIGINT'}, {python: 'float', duckdb: 'DOUBLE'}, {python: 'str', duckdb: 'VARCHAR'}, {python: 'bool', duckdb: 'BOOLEAN'}, {python: 'UploadFile', duckdb: 'UPLOAD'}], recursive := true)
), params AS (
    SELECT handler_name, list(concat_ws(' ', name, duckdb, 'DEFAULT ' || default_value,
               nullif(array_to_string(list_transform(regexp_extract_all(limits, '(?:ge|gt|le|lt|min_length|max_length)=[0-9.]+'), lambda l: upper(replace(l, '=', ' '))), ' '), '')) ORDER BY position) AS params
    FROM inputs JOIN type_names ON python = regexp_extract(python_type, '^(?:Annotated\[)?(\w+)', 1) GROUP BY ALL
), answers AS (
    SELECT r.handler_name, t.peek AS answer_type FROM routes r JOIN ast t ON t.parent_id = r.function_id AND t.type = 'type'
), written AS (
    SELECT b.backend, r.start_line, r.method, h.sql, concat(nullif(replace(trim(prefix, '/'), '/', '_'), '') || '_', r.handler_name) AS route,
           concat(prefix, replace(replace(r.path, '{', ':'), '}', '')) AS path,
           nullif(regexp_extract(evidence, 'status_code=(\d+)', 1), '') AS status, nullif(regexp_extract(evidence, 'Depends\((\w+)\)', 1), '') AS auth,
           answer_type = 'StreamingResponse' AS streams, NOT streams AND answer_type <> 'str' AND NOT starts_with(answer_type, 'list[') AS one_object,
           nullif(missing.status, '') AS empty_status, missing.detail AS empty_detail, coalesce(p.params, []) AS params
    FROM routes r
    CROSS JOIN UNNEST(['duckdb', 'postgres', 'sqlite', 'mysql']) AS b(backend)
    LEFT JOIN handlers h ON h.handler = r.handler_name AND coalesce(h.backend, b.backend) = b.backend
    LEFT JOIN params p USING (handler_name) LEFT JOIN answers a USING (handler_name)
    CROSS JOIN UNNEST(list_distinct(['', coalesce(also_under, '')])) AS u(prefix)
)
FROM written ORDER BY backend, start_line, path;

CREATE OR REPLACE TABLE generated_files AS
SELECT backend, trim(tera_render('routes.tera', {auths: list_filter(list(DISTINCT auth), lambda a: a IS NOT NULL), routes: list(g ORDER BY start_line, path)}::JSON,
                                 autoescape := false, template_path := 'templates/*.tera'), chr(10)) AS text
FROM generated g WHERE sql IS NOT NULL GROUP BY ALL;
COPY (SELECT text FROM generated_files WHERE backend = 'duckdb') TO 'generated_duckdb.sql' (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');
COPY (SELECT text FROM generated_files WHERE backend = 'postgres') TO 'generated_postgres.sql' (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');
COPY (SELECT text FROM generated_files WHERE backend = 'sqlite') TO 'generated_sqlite.sql' (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');
COPY (SELECT text FROM generated_files WHERE backend = 'mysql') TO 'generated_mysql.sql' (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');

-- Routes that the FastAPI app has and quackapi has no SQL for. `write` on DuckDB is expected: two FastAPI processes cannot write one file.
SELECT backend, method, path, route AS route_without_sql FROM generated WHERE sql IS NULL;
