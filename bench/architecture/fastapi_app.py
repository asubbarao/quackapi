"""The same routes in FastAPI over the same DuckDB file, written the ordinary way."""

import os
from datetime import datetime
from decimal import Decimal

import duckdb
from fastapi import FastAPI, HTTPException, Query
from pydantic import BaseModel

app = FastAPI()
db = duckdb.connect(os.environ["BENCH_DB"], read_only=os.environ.get("BENCH_RO") == "1")


class Item(BaseModel):
    id: int
    name: str
    price: Decimal
    updated_at: datetime


class Region(BaseModel):
    region: int
    n: int
    total: float


class Write(BaseModel):
    id: int
    note: str


def fetch(sql, params=()):
    cur = db.cursor().execute(sql, params)
    names = [c[0] for c in cur.description]
    return [dict(zip(names, row)) for row in cur.fetchall()]


@app.get("/hello")
def hello():
    return [{"msg": "world"}]


@app.get("/items/{id}", response_model=list[Item])
def item(id: int):
    return fetch("SELECT id, name, price, updated_at FROM items WHERE id = ?", [id])


@app.get("/rows", response_model=list[Item])
def rows(n: int = Query(1000, le=200000)):
    return fetch("SELECT * FROM items ORDER BY id LIMIT ?", [n])


@app.get("/agg", response_model=list[Region])
def agg():
    return fetch("SELECT region, count(*) AS n, sum(amount) AS total FROM events GROUP BY region ORDER BY region")


@app.get("/heavy")
def heavy():
    return fetch(
        "SELECT count(*) AS n FROM (SELECT item_id, sum(amount) AS total, max(ts) AS last"
        " FROM events GROUP BY item_id HAVING total > 1)"
    )


@app.post("/writes", status_code=201)
def write(body: Write):
    return fetch("INSERT INTO writes SELECT ?, ? RETURNING id", [body.id, body.note])


@app.post("/bump/{id}")
def bump(id: int):
    try:
        return fetch("UPDATE counters SET n = n + 1 WHERE id = ? RETURNING n", [id])
    except duckdb.TransactionException as e:
        raise HTTPException(500, str(e))
