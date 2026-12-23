import duckdb
c=duckdb.connect(":memory:", config={'allow_unsigned_extensions':'true'}); c.execute("LOAD 'quackapi.duckdb_extension'")
c.execute("CREATE TABLE log(step INT, n BIGINT)")
A="""WITH steps AS (SELECT i AS idx, format('INSERT INTO log(step,n) VALUES ({}, nextval(''seq''))', i) AS s FROM range(1,201) t(i)),
ran AS (SELECT array_agg(quackapi_selfdispatch(s) ORDER BY idx) AS rs FROM steps) SELECT len(rs) FROM ran"""
B="""WITH steps AS (SELECT s, idx FROM unnest(list_transform(range(1,201), lambda i: format('INSERT INTO log(step,n) VALUES ({}, nextval(''seq''))', i))) WITH ORDINALITY AS u(s, idx)),
ran AS (SELECT array_agg(quackapi_selfdispatch(s)) AS rs FROM steps) SELECT len(rs) FROM ran"""
D="""WITH steps(idx, s) AS (VALUES (1,'CREATE TABLE scratch(id INT)'),(2,'ALTER TABLE scratch ADD COLUMN name VARCHAR'),(3,$$INSERT INTO scratch VALUES (1,'a')$$),(4,'SELECT count(*) AS n FROM scratch'),(5,'DROP TABLE scratch'))
SELECT list_transform(array_agg(quackapi_selfdispatch(s) ORDER BY idx), lambda r: r.status) FROM steps"""
for mt in (256, 0):
    c.execute(f"SET quackapi_selfdispatch_max_threads = {mt}")
    for name, sql in (("array_agg ORDER BY", A), ("WITH ORDINALITY", B)):
        bad=[]
        for trial in range(10):
            c.execute("DELETE FROM log; CREATE OR REPLACE SEQUENCE seq"); c.execute(sql)
            bad.append(c.execute("SELECT count(*) FILTER (WHERE step<>n) FROM log").fetchone()[0])
        print(f"max_threads={mt} {name}: out-of-order steps per trial of 200:", bad)
    print(f"max_threads={mt} dependent DDL as rows, 10 trials:", [c.execute(D).fetchone()[0] for _ in range(10)][:3], "...")
