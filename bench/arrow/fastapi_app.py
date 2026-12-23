"""The routes of quackapi.sql in FastAPI, with DuckDB for the data and pyarrow for Arrow."""

import datetime
import os
from contextlib import asynccontextmanager

import duckdb
import pyarrow as pa
from fastapi import FastAPI, Request, Response
from fastapi.responses import StreamingResponse
from pydantic import BaseModel

STREAM = "application/vnd.apache.arrow.stream"
database = duckdb.connect()
QUERY = "SELECT id, name, price, sold_at FROM trades WHERE id < $n"


@asynccontextmanager
async def lifespan(app):
    database.execute(f"SET threads = {os.environ['DUCKDB_THREADS']}")
    database.execute(open(os.path.join(os.path.dirname(__file__), "seed.sql")).read())
    yield


app = FastAPI(lifespan=lifespan)


class Trade(BaseModel):
    id: int
    name: str
    price: float
    sold_at: datetime.datetime


@app.get("/json")
def as_json(n: int) -> list[Trade]:
    result = database.cursor().execute(QUERY, {"n": n})
    return [Trade(id=row[0], name=row[1], price=row[2], sold_at=row[3]) for row in result.fetchall()]


@app.get("/arrow")
def as_arrow(n: int):
    table = database.cursor().execute(QUERY, {"n": n}).to_arrow_table()
    sink = pa.BufferOutputStream()
    with pa.ipc.new_stream(sink, table.schema) as writer:
        writer.write_table(table)
    return Response(sink.getvalue().to_pybytes(), media_type=STREAM)


@app.get("/arrow-stream")
def as_arrow_stream(n: int):
    def pieces():
        reader = database.cursor().execute(QUERY, {"n": n}).to_arrow_reader(30_000)
        sink = pa.BufferOutputStream()
        writer = pa.ipc.new_stream(sink, reader.schema)
        for batch in reader:
            writer.write_batch(batch)
            yield sink.getvalue().to_pybytes()
            sink = pa.BufferOutputStream()
            writer = Continue(sink, reader.schema)
        yield b"\xff\xff\xff\xff\0\0\0\0"

    return StreamingResponse(pieces(), media_type=STREAM)


class Continue:
    """Batches of a stream whose schema has been sent."""

    def __init__(self, sink, schema):
        self.sink = sink

    def write_batch(self, batch):
        self.sink.write(batch.serialize())


@app.post("/insert-json", status_code=201)
def insert_json(trades: list[Trade]):
    cursor = database.cursor()
    rows = pa.Table.from_pylist([trade.model_dump() for trade in trades])
    return {"n": cursor.execute("INSERT INTO inbox SELECT id, name, price, sold_at FROM rows").fetchone()[0]}


@app.post("/insert-arrow", status_code=201)
async def insert_arrow(request: Request):
    rows = pa.ipc.open_stream(await request.body()).read_all()
    return {"n": database.cursor().execute("INSERT INTO inbox SELECT id, name, price, sold_at FROM rows").fetchone()[0]}
