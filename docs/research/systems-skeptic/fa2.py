import duckdb
from fastapi import FastAPI
db = duckdb.connect(":memory:")
db.execute("CREATE TABLE counter (k INTEGER PRIMARY KEY, n BIGINT); INSERT INTO counter VALUES (1, 0)")
app = FastAPI()
@app.get("/hello")
def hello():
    c = db.cursor(); r = c.execute("SELECT 'world' AS msg").fetchall(); c.close()
    return [{"msg": r[0][0]}]
@app.get("/ahello")
async def ahello():
    return [{"msg": "world"}]
@app.get("/heavy")
def heavy(n: int = 400000000):
    c = db.cursor(); r = c.execute("SELECT sum(hash(i)) AS h FROM range(?::BIGINT) t(i)", [n]).fetchall(); c.close()
    return [{"h": str(r[0][0])}]
@app.post("/bump")
def bump():
    c = db.cursor(); r = c.execute("UPDATE counter SET n = n + 1 WHERE k = 1 RETURNING n").fetchall(); c.close()
    return {"n": r[0][0]}
