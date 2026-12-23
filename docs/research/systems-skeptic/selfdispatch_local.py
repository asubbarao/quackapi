import duckdb, time, json
c=duckdb.connect(":memory:", config={'allow_unsigned_extensions':'true'}); c.execute("LOAD 'quackapi.duckdb_extension'")
def q(sql, show=True):
    t=time.time(); r=c.execute(sql).fetchall(); ms=round((time.time()-t)*1000,1)
    if show: print("   ->", str(r)[:600], f"[{ms} ms]")
    return r, ms
print("threads", c.execute("select current_setting('threads')").fetchone())
c.execute("CREATE SEQUENCE seq; CREATE TABLE log(step INT, n BIGINT, ts TIMESTAMP DEFAULT now())")
print("S1a ordered steps as ONE dispatch (multi-statement text): create, alter, insert, select, drop")
q("""WITH steps AS (SELECT * FROM (VALUES
  (1,'CREATE TABLE scratch(id INT)'),(2,'ALTER TABLE scratch ADD COLUMN name VARCHAR'),
  (3,$$INSERT INTO scratch VALUES (1,'a'),(2,'b')$$),(4,'CREATE TABLE kept AS SELECT count(*) AS n, max(name) AS last FROM scratch'),
  (5,'DROP TABLE scratch'),(6,'SELECT * FROM kept')) t(idx, s)),
program AS (SELECT string_agg(s, '; ' ORDER BY idx) AS sql FROM steps),
ran AS (SELECT quackapi_selfdispatch(sql) AS r FROM program)
SELECT r.status, r.rows, r.error FROM ran""")
q("SELECT table_name FROM information_schema.tables ORDER BY 1")
print("S1b does array_agg(selfdispatch(...) ORDER BY idx) run rows in order? 200 steps each logging nextval")
q("""WITH steps AS (SELECT i AS idx, format('INSERT INTO log(step,n) VALUES ({}, nextval(''seq''))', i) AS s FROM range(1,201) t(i)),
ran AS (SELECT array_agg(quackapi_selfdispatch(s) ORDER BY idx) AS rs FROM steps)
SELECT len(rs), list_count(list_filter(rs, lambda r: r.status=200)) FROM ran""")
q("SELECT count(*) AS steps, count(*) FILTER (WHERE step <> n) AS out_of_order FROM log")
c.execute("DELETE FROM log; DROP SEQUENCE seq; CREATE SEQUENCE seq")
print("S1c same, fed through unnest WITH ORDINALITY (no ORDER BY in the aggregate)")
q("""WITH steps AS (SELECT s, idx FROM unnest(list_transform(range(1,201), lambda i: format('INSERT INTO log(step,n) VALUES ({}, nextval(''seq''))', i))) WITH ORDINALITY AS u(s, idx)),
ran AS (SELECT array_agg(quackapi_selfdispatch(s)) AS rs FROM steps) SELECT len(rs) FROM ran""")
q("SELECT count(*) AS steps, count(*) FILTER (WHERE step <> n) AS out_of_order FROM log")
print("S1d dependent stages across CTEs: stage 2's statements are built from stage 1's receipts")
q("""WITH s1 AS (SELECT quackapi_selfdispatch('CREATE TABLE stage(id INT); INSERT INTO stage SELECT * FROM range(5); SELECT max(id) AS m FROM stage') AS r),
s2 AS (SELECT quackapi_selfdispatch(format('ALTER TABLE stage ADD COLUMN sq INT; UPDATE stage SET sq = id * {}; SELECT sum(sq) AS total FROM stage', r.rows[1].m)) AS r FROM s1),
s3 AS (SELECT r.rows[1].total AS total, quackapi_selfdispatch('DROP TABLE stage') AS d FROM s2)
SELECT total, d.status FROM s3""")
print("S1e failure in the middle: what does the receipt say, do later steps run")
q("""SELECT r.status, r.error, r.body FROM (SELECT quackapi_selfdispatch('CREATE TABLE f1(a INT); INSERT INTO f1 VALUES (''x''); CREATE TABLE f2(a INT)') AS r)""")
q("SELECT table_name FROM information_schema.tables WHERE table_name LIKE 'f%'")
print("S2 fan-out to slow upstream APIs (100 ms each)")
for n in (1, 10, 32, 100):
    r, ms = q(f"""WITH calls AS (SELECT i, format('http://127.0.0.1:8050/api/{{}}?ms=100', i) AS url FROM range({n}) t(i)),
    got AS (SELECT array_agg(quackapi_post(url, '{{}}')) AS rs FROM calls)
    SELECT len(rs), list_count(list_filter(rs, lambda r: r.status=200)), list_sum(list_transform(rs, lambda r: (r.body::JSON->>'value')::BIGINT)) FROM got""", show=False)
    print(f"   scalar quackapi_post x{n}: {r} wall {ms} ms (serial would be {n*100} ms)")
for n in (10, 32, 100):
    r, ms = q(f"""WITH calls AS (SELECT format($$SELECT (quackapi_post('http://127.0.0.1:8050/api/{{}}?ms=100', '{{{{}}}}')).status AS st$$, i) AS s FROM range({n}) t(i)),
    got AS (SELECT array_agg(quackapi_selfdispatch(s)) AS rs FROM calls)
    SELECT len(rs), list_count(list_filter(rs, lambda r: r.rows[1].st=200)) FROM got""", show=False)
    print(f"   selfdispatch(SQL that posts) x{n}: {r} wall {ms} ms (serial {n*100} ms)")
print("S2b CPU fan-out: 16 dispatched aggregations vs the same 16 run one after another")
heavy="SELECT sum(hash(i)) AS h FROM range(30000000) t(i)"
r, ms1 = q(f"SELECT len(array_agg(quackapi_selfdispatch('{heavy}'))) FROM range(16)", show=False)
t=time.time(); [c.execute(heavy).fetchall() for _ in range(16)]; ms2=round((time.time()-t)*1000,1)
c.execute("SET threads=1"); t=time.time(); [c.execute(heavy).fetchall() for _ in range(4)]; ms3=round((time.time()-t)*1000/4*16,1); c.execute("SET threads=4")
print(f"   dispatched x16: {ms1} ms; 16 plain statements in a row (each already 4-thread parallel): {ms2} ms; single-thread estimate: {ms3} ms")
