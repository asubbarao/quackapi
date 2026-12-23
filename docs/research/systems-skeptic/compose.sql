CREATE MACRO quote_literal(s) AS chr(39) || replace(s, chr(39), chr(39) || chr(39)) || chr(39);
CREATE ROUTE report POST '/report/:run' PARAM n INTEGER DEFAULT 10 GE 1 LE 50 AS
WITH calls AS (
    SELECT i, quackapi_post(format('http://127.0.0.1:8050/api/{}?ms=100', i), '{}') AS r FROM range($n::INTEGER) t(i)
), answers AS (
    SELECT list({api: i, status: r.status, value: (r.body::JSON->>'value')::BIGINT} ORDER BY i) AS rows FROM calls
), saved AS (
    SELECT rows, 'work/report-' || $run::INTEGER || '.json' AS path,
           quackapi_selfdispatch(format('COPY (SELECT unnest({}::STRUCT(api BIGINT, status INTEGER, "value" BIGINT)[], recursive := true)) TO {} (FORMAT json)',
                                        quote_literal(rows::VARCHAR), quote_literal('work/report-' || $run::INTEGER || '.json'))) AS w
    FROM answers
), checked AS (
    SELECT path, w.status AS write_status, quackapi_selfdispatch(format('SELECT count(*) AS n, sum("value") AS total FROM read_json({})', quote_literal(path))) AS back FROM saved
)
SELECT path, write_status, back.rows[1].n::BIGINT AS rows_on_disk, back.rows[1].total::BIGINT AS total FROM checked
