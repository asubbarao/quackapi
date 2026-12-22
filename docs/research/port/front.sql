-- The scaling shape: this process only serves HTTP; a second DuckDB holds the data and does the scan.
-- The two talk over the Quack protocol. Started by the workflow after `duckdb -serve quack:compute`.
INSTALL quackapi FROM community;
LOAD quackapi;
INSTALL quack;
LOAD quack;
CREATE ROUTE bucket_stats GET '/stats/:bucket' ENVELOPE object AS
SELECT * FROM quack_query(
    'quack:127.0.0.1:9494',
    format('SELECT count(*) AS n, round(avg(v), 4) AS mean FROM events WHERE bucket = {}', $bucket::INTEGER),
    disable_ssl := true, token := getenv('QUACK_TOKEN')
);
CREATE ROUTE bucket_stats_dispatch GET '/stats2/:bucket' ENVELOPE object AS
SELECT run.status, run.rows FROM (SELECT quackapi_selfdispatch(format(
    'FROM quack_query(''quack:127.0.0.1:9494'', ''SELECT count(*) AS n, round(avg(v), 4) AS mean FROM events WHERE bucket = {}'', disable_ssl := true, token := getenv(''QUACK_TOKEN''))',
    $bucket::INTEGER)) AS run);
SELECT * FROM quackapi_serve(8001, block := true);
