import os
from datetime import datetime
from decimal import Decimal
from typing import Annotated

import duckdb
from fastapi import Depends, FastAPI, HTTPException, Query
from pydantic import BaseModel, Field

db = duckdb.connect(os.environ.get("DB", "fa.duckdb"))
app = FastAPI()


def cur():
    c = db.cursor()
    try:
        yield c
    finally:
        c.close()


Cur = Annotated[duckdb.DuckDBPyConnection, Depends(cur)]


class Item(BaseModel):
    id: int
    name: str
    price: Decimal
    category: str
    created: datetime


class Stat(BaseModel):
    category: str
    n: int
    avg_price: float
    latest: datetime


class OrderIn(BaseModel):
    item_id: int = Field(ge=1)
    qty: int = Field(ge=1, le=100)
    note: str = Field(default="", max_length=200)


class Order(OrderIn):
    id: int
    ts: datetime


def rows(c):
    cols = [d[0] for d in c.description]
    return [dict(zip(cols, r)) for r in c.fetchall()]


@app.get("/hello")
def hello():
    return [{"msg": "world"}]


@app.get("/items/{id}", response_model=Item)
def item(id: int, c: Cur):
    r = rows(c.execute("SELECT id, name, price, category, created FROM items WHERE id = ?", [id]))
    if not r:
        raise HTTPException(404)
    return r[0]


@app.get("/search", response_model=list[Item])
def search(c: Cur, category: Annotated[str, Query(min_length=1, max_length=20)],
           limit: Annotated[int, Query(ge=1, le=1000)] = 100):
    return rows(c.execute(
        "SELECT id, name, price, category, created FROM items WHERE category = ? ORDER BY id LIMIT ?",
        [category, limit]))


@app.get("/stats", response_model=list[Stat])
def stats(c: Cur):
    return rows(c.execute(
        "SELECT category, count(*) AS n, avg(price) AS avg_price, max(created) AS latest "
        "FROM items GROUP BY category ORDER BY category"))


@app.post("/orders", response_model=Order, status_code=201)
def new_order(o: OrderIn, c: Cur):
    return rows(c.execute(
        "INSERT INTO orders (item_id, qty, note) VALUES (?, ?, ?) RETURNING id, item_id, qty, note, ts",
        [o.item_id, o.qty, o.note]))[0]
