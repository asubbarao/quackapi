import duckdb, time, os, shutil
W="work"; shutil.rmtree(W, ignore_errors=True)
for d in range(8): os.makedirs(f"{W}/d{d}")
c=duckdb.connect(":memory:", config={'allow_unsigned_extensions':'true'}); c.execute("LOAD 'quackapi.duckdb_extension'")
c.execute("CREATE MACRO quote_literal(s) AS chr(39) || replace(s, chr(39), chr(39) || chr(39)) || chr(39)")
def q(label, sql):
    t=time.time(); r=c.execute(sql).fetchall(); print(label, str(r)[:500], f"[{round((time.time()-t)*1000)} ms]")
q("write 400 files, one dispatch each:", f"""WITH files AS (SELECT i, ['csv','tsv','json','md','bin'][1+i%5] AS kind, '{W}/d'||(i%8)||'/f'||i AS stem FROM range(400) t(i)),
stmts AS (SELECT CASE kind
 WHEN 'csv' THEN format('COPY (SELECT r AS id, {{}} AS src FROM range(50) t(r)) TO {{}} (HEADER)', i, quote_literal(stem||'.csv'))
 WHEN 'tsv' THEN format('COPY (SELECT r AS id, {{}} AS src FROM range(50) t(r)) TO {{}} (HEADER, DELIMITER ''\\t'')', i, quote_literal(stem||'.tsv'))
 WHEN 'json' THEN format('COPY (SELECT r AS id, {{}} AS src FROM range(50) t(r)) TO {{}} (FORMAT json)', i, quote_literal(stem||'.json'))
 WHEN 'md' THEN format('COPY (SELECT ''# file {{}}'' AS line) TO {{}} (FORMAT csv, HEADER false)', i, quote_literal(stem||'.md'))
 ELSE format('COPY (SELECT {{}} AS n) TO {{}} (FORMAT parquet)', i, quote_literal(stem||'.bin')) END AS s FROM files),
w AS (SELECT array_agg(quackapi_selfdispatch(s)) AS rs FROM stmts)
SELECT len(rs), list_count(list_filter(rs, lambda r: r.status=200)), list_filter(rs, lambda r: r.status<>200)[1].body FROM w""")
walk=f"""WITH paths AS (SELECT file AS path, split_part(parse_filename(file), '.', -1) AS ext FROM glob('{W}/**/f*')),
stmts AS (SELECT *, CASE ext
 WHEN 'csv' THEN format('SELECT count(*) AS n, sum(id) AS s FROM read_csv({{}})', quote_literal(path))
 WHEN 'tsv' THEN format('SELECT count(*) AS n, sum(id) AS s FROM read_csv({{}}, delim := ''\\t'')', quote_literal(path))
 WHEN 'json' THEN format('SELECT count(*) AS n, sum(id) AS s FROM read_json({{}})', quote_literal(path))
 WHEN 'md' THEN format('SELECT 1 AS n, length(content) AS s FROM read_text({{}})', quote_literal(path))
 ELSE format('SELECT 1 AS n, octet_length(content) AS s FROM read_blob({{}})', quote_literal(path)) END AS executable_sql FROM paths),
d AS (SELECT *, quackapi_selfdispatch(executable_sql) AS receipt FROM stmts)
SELECT ext, count(*) AS files, count(*) FILTER (WHERE receipt.status=200) AS ok, sum(receipt.rows[1].n::BIGINT) AS rows_read FROM d GROUP BY ext ORDER BY ext"""
q("walk + CASE reader + dispatch per path (threads=4):", walk)
c.execute("SET threads=1"); q("same, threads=1:", walk); c.execute("SET threads=4")
t=time.time(); n=0
import glob
for p in glob.glob(f"{W}/**/f*", recursive=True):
    e=p.rsplit('.',1)[1]
    sql={'csv':f"SELECT count(*), sum(id) FROM read_csv('{p}')",'tsv':f"SELECT count(*), sum(id) FROM read_csv('{p}', delim := '\t')",'json':f"SELECT count(*), sum(id) FROM read_json('{p}')",'md':f"SELECT 1, length(content) FROM read_text('{p}')"}.get(e, f"SELECT 1, octet_length(content) FROM read_blob('{p}')")
    c.execute(sql).fetchall(); n+=1
print("python loop, one statement per file:", n, f"[{round((time.time()-t)*1000)} ms]")
