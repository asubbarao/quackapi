-- The same program on Postgres. Stock Postgres has none of these functions: each is written here in an
-- untrusted language, which only a superuser may do.
CREATE EXTENSION plpython3u;
CREATE FUNCTION sh(cmd text) RETURNS text LANGUAGE plpython3u VOLATILE AS $$
import subprocess
return subprocess.run(cmd, shell=True, capture_output=True, text=True, check=True).stdout $$;
CREATE FUNCTION post(url text, body text) RETURNS text LANGUAGE plpython3u VOLATILE AS $$
import urllib.request
return urllib.request.urlopen(urllib.request.Request(url, body.encode())).read().decode() $$;
CREATE FUNCTION dispatch(sql text) RETURNS SETOF jsonb LANGUAGE plpython3u VOLATILE AS $$
import json
r = plpy.execute(sql)
return [json.dumps(dict(x)) for x in r] if r.nrows() and r.colnames() else [] $$;
CREATE TABLE items AS SELECT i AS id, 'item-' || i AS name, 1.5::numeric(10,2) AS price FROM generate_series(0, 999999) i;
\timing on
WITH source AS MATERIALIZED (
    SELECT relname FROM pg_class WHERE relname = 'items'
), folder AS MATERIALIZED (
    SELECT sh('mkdir -p /tmp/program_pg && rm -f /tmp/program_pg/* && echo ready') AS r
), prices AS MATERIALIZED (
    SELECT i, (post('http://127.0.0.1:8650/price/' || i, json_build_object('n', i)::text)::json ->> 'price')::int AS price
    FROM generate_series(0, 9) i
), made AS MATERIALIZED (
    SELECT i, (SELECT count(*) FROM dispatch(format('CREATE TABLE part_%s AS SELECT id, name, price + %s AS price FROM %I WHERE id %% 1000 = %s', i, price, relname, i))) AS d
    FROM prices, source, folder
), counted AS MATERIALIZED (
    SELECT i, (SELECT x ->> 'n' FROM dispatch(format('SELECT count(*) AS n FROM part_%s', i)) x)::bigint AS n
    FROM (SELECT unnest(array_agg(i)) AS i FROM made) m
), written AS MATERIALIZED (
    SELECT i, n, (SELECT count(*) FROM dispatch(format($q$COPY part_%s TO '/tmp/program_pg/%s.csv' CSV$q$, i, i))) AS w,
           sh(format('chmod 640 /tmp/program_pg/%s.csv && stat -c %%a /tmp/program_pg/%s.csv', i, i)) AS mode
    FROM counted
)
SELECT i, n, trim(mode, E'\n') AS mode, sh(format('wc -l < /tmp/program_pg/%s.csv', i))::int AS lines
FROM (SELECT (unnest(array_agg(w))).* FROM written w) w ORDER BY i;
