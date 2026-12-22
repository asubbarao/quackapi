import duckdb, time, os, subprocess, urllib.request, json, threading
EXT="quackapi.duckdb_extension"
def con(path=":memory:"):
    c=duckdb.connect(path, config={'allow_unsigned_extensions':'true'}); c.execute(f"LOAD '{EXT}'"); return c
def get(url, method="GET", data=None):
    try:
        r=urllib.request.urlopen(urllib.request.Request(url, method=method, data=data, headers={'content-type':'application/json'}), timeout=120); return r.status, r.read()[:300]
    except urllib.error.HTTPError as e: return e.code, e.read()[:300]
    except Exception as e: return type(e).__name__, str(e)[:100]
# T7 restart: routes persisted?
if os.path.exists("t7.duckdb"): os.remove("t7.duckdb")
c=con("t7.duckdb"); c.execute("CREATE TABLE t(a INT)"); c.execute("CREATE ROUTE r GET '/r' AS SELECT * FROM t")
print("T7 routes before close:", c.execute("select count(*) from quackapi_routes()").fetchone()); c.close()
c=con("t7.duckdb"); print("T7 routes after reopen:", c.execute("select count(*) from quackapi_routes()").fetchone(), "tables:", c.execute("show tables").fetchall())
# is CREATE ROUTE transactional?
c.execute("BEGIN"); c.execute("CREATE ROUTE r2 GET '/r2' AS SELECT 1 AS x"); c.execute("ROLLBACK")
print("T7b route count after BEGIN; CREATE ROUTE; ROLLBACK:", c.execute("select count(*) from quackapi_routes()").fetchone()); c.close()
# T11 startup time: default vs httplib
for opts in ("access_log := false", "access_log := false, http_client := 'httplib'"):
    c=con(); t=time.time(); c.execute(f"SELECT * FROM quackapi_serve(8010, {opts})").fetchall(); print("T11 serve() returned after s:", round(time.time()-t,2), "|", opts); c.execute("select * from quackapi_stop(8010)"); c.close()
# T12 schema drift
c=con(); c.execute("CREATE TABLE people (id INTEGER, name VARCHAR, email VARCHAR)"); c.execute("INSERT INTO people VALUES (1,'ann','a@x.io')")
c.execute("CREATE ROUTE people GET '/people' AS SELECT * FROM people")
c.execute("CREATE ROUTE pname GET '/pname' AS SELECT id, name FROM people")
c.execute("CREATE ROUTE sql POST '/sql' PARAM sql VARCHAR AS $sql")
try: c.execute("CREATE ROUTE bad GET '/bad' AS SELECT nope FROM people")
except Exception as e: print("T12 broken SQL at CREATE:", str(e)[:120])
c.execute("SELECT * FROM quackapi_serve(8011, access_log := false, http_client := 'httplib', memory_limit := '1GB', query_timeout_ms := 60000)")
B="http://127.0.0.1:8011"
print("T12 before:", get(B+"/people"))
c.execute("ALTER TABLE people ADD COLUMN ssn VARCHAR DEFAULT '111-22-3333'")
print("T12 after ADD COLUMN ssn (SELECT * route):", get(B+"/people"))
c.execute("ALTER TABLE people RENAME COLUMN name TO full_name")
print("T12 after RENAME name (explicit-column route):", get(B+"/pname"))
print("T12 openapi still advertises:", json.loads(get(B+"/openapi.json")[1].decode() if False else urllib.request.urlopen(B+"/openapi.json").read())["paths"]["/pname"]["get"]["responses"]["200"]["content"]["application/json"]["schema"])
# OOM behavior
print("T4 OOM:", get(B+"/sql","POST",json.dumps({"sql":"SELECT len(list(i)) FROM range(2000000000) t(i)"}).encode()))
print("T4 alive after OOM:", get(B+"/people")[0])
# exec route: what can a caller do
print("T13 exec route can stop server/read files:", get(B+"/sql","POST",json.dumps({"sql":"SELECT count(*) AS lines FROM read_csv('/etc/passwd', sep='\\x01', header=false)"}).encode()))
# multi-statement atomicity in exec route
print("T14 batch:", get(B+"/sql","POST",json.dumps({"sql":"CREATE TABLE acct(n INT); INSERT INTO acct VALUES (1); INSERT INTO acct VALUES ('x'); "}).encode()))
print("T14 rows after failed batch:", get(B+"/sql","POST",json.dumps({"sql":"SELECT count(*) AS c FROM acct"}).encode()))
