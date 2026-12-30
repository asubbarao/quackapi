"""FastAPI half of the comparison. generate.sql writes quackapi's routes from this file.

Written the way the FastAPI docs recommend: typed Pydantic models, no custom response class.
BACKEND picks the data path, so both ends of a track read the same store:
  duckdb  sync handlers, one DuckDB cursor per thread over the same read-only file quackapi reads
  sync    sync handlers, psycopg3 pool on Postgres
  async   async handlers, asyncpg pool on Postgres
  mysql   async handlers, asyncmy pool on MySQL
  sqlite  sync handlers, one connection of Python's own sqlite3 module per thread
DATA picks the routes over the richer data (fastapi_data.py): rich, big or writable.
"""

import os
import re
import threading
from contextlib import asynccontextmanager
from functools import lru_cache
from typing import Annotated

import anyio.to_thread
from fastapi import Depends, FastAPI, HTTPException, Query, UploadFile, status
from fastapi.middleware.gzip import GZipMiddleware
from fastapi.responses import PlainTextResponse, StreamingResponse
from fastapi.security import APIKeyHeader
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, Field

from fastapi_data import (
    DUCKDB_PAGES,
    POSTGRES_PAGES,
    add_big_routes,
    add_data_routes,
    add_sqlite_writable_routes,
    add_writable_routes,
)

BACKEND = os.environ["BACKEND"]
DATA = os.environ.get("DATA", "rich")
DSN = os.environ.get("PG_DSN", "")
DUCKDB_FILE = os.environ.get("BENCH_DB", "")
THREADS = int(os.environ["THREADS"])
POOL = int(os.environ["POOL"])
DUCKDB_CONFIG = {"threads": os.environ.get("DUCKDB_THREADS", "1")}
if "DUCKDB_MEMORY" in os.environ:
    DUCKDB_CONFIG["memory_limit"] = os.environ["DUCKDB_MEMORY"]


class Message(BaseModel):
    message: str


class World(BaseModel):
    id: int
    randomnumber: int


class Order(BaseModel):
    id: int
    region: str
    customer: str
    amount: float
    quantity: int
    note: str


class RegionStats(BaseModel):
    region: str
    orders: int
    quantity: int
    largest: float


class ItemIn(BaseModel):
    name: str = Field(min_length=1, max_length=32)
    price: float = Field(ge=0, le=10000)
    quantity: int = Field(ge=1, le=1000)


class ItemOut(BaseModel):
    name: str
    price: float
    quantity: int


class WriteIn(BaseModel):
    id: int
    note: str = Field(min_length=1, max_length=64)


class WriteOut(BaseModel):
    id: int


class Secure(BaseModel):
    ok: bool


class NoteIn(BaseModel):
    note: str


class NoteOut(BaseModel):
    characters: int


class UploadOut(BaseModel):
    filename: str
    bytes: int


class Event(BaseModel):
    id: int
    message: str


# One statement per route; $n placeholders work in DuckDB and asyncpg, psycopg gets %(pn)s.
SQL = {
    "world": "SELECT id, randomnumber FROM world WHERE id = $1",
    "orders": "SELECT id, region, customer, amount, quantity, note FROM orders WHERE id >= $1 ORDER BY id LIMIT $2",
    "stats": "SELECT region, count(*) AS orders, sum(quantity)::BIGINT AS quantity, max(amount) AS largest "
    "FROM orders WHERE quantity >= $1 GROUP BY region ORDER BY region",
    "write": "INSERT INTO writes (id, note) VALUES ($1, $2) RETURNING id",
}

pool = None
duck = None
local = threading.local()


class MySqlPool:
    """An asyncmy pool that answers to asyncpg's fetch and fetchrow, so both databases have the same handlers."""

    @classmethod
    async def open(cls):
        import asyncmy
        from asyncmy.cursors import DictCursor

        self = cls()
        address = dict(part.split("=", 1) for part in os.environ["MYSQL_DSN"].split())
        address["db"] = address.pop("database")
        address["port"] = int(address["port"])
        self.pool = await asyncmy.create_pool(
            **address, minsize=POOL, maxsize=POOL, autocommit=True, cursor_cls=DictCursor
        )
        return self

    async def fetch(self, sql: str, *args):
        text, order = mysql_sql(sql)
        async with self.pool.acquire() as connection, connection.cursor() as cursor:
            await cursor.execute(text, [args[position] for position in order])
            return await cursor.fetchall()

    async def fetchrow(self, sql: str, *args):
        rows = await self.fetch(sql, *args)
        return rows[0] if rows else None

    async def close(self):
        self.pool.close()
        await self.pool.wait_closed()


@lru_cache
def mysql_sql(sql: str) -> tuple[str, list[int]]:
    """MySQL has no :: casts, and its placeholders have no numbers, so $1 used twice is sent twice."""
    plain = re.sub(r"::\w+", "", sql)
    return re.sub(r"\$\d+", "%s", plain), [int(number) - 1 for number in re.findall(r"\$(\d+)", plain)]


@asynccontextmanager
async def lifespan(_: FastAPI):
    global pool, duck
    anyio.to_thread.current_default_thread_limiter().total_tokens = THREADS
    if BACKEND == "async":
        import asyncpg

        pool = await asyncpg.create_pool(DSN, min_size=POOL, max_size=POOL)
        yield
        await pool.close()
    elif BACKEND == "sync":
        from psycopg.rows import dict_row
        from psycopg_pool import ConnectionPool

        with ConnectionPool(
            DSN, min_size=POOL, max_size=POOL, kwargs={"row_factory": dict_row, "autocommit": True}
        ) as pool:
            yield
    elif BACKEND == "mysql":
        pool = await MySqlPool.open()
        yield
        await pool.close()
    elif BACKEND == "sqlite":
        yield
    else:
        import duckdb

        duck = duckdb.connect(DUCKDB_FILE, read_only=DATA != "writable", config=DUCKDB_CONFIG)
        yield
        duck.close()


app = FastAPI(lifespan=lifespan)
api_key = APIKeyHeader(name="X-API-Key", auto_error=False)


def require_key(key: Annotated[str | None, Depends(api_key)]) -> None:
    if key is None:
        raise HTTPException(status.HTTP_401_UNAUTHORIZED, "Not authenticated")
    if key != "bench-secret":
        raise HTTPException(status.HTTP_401_UNAUTHORIZED, "Invalid authentication credentials")


def fetch(name: str, *args):
    query = {"sync": query_psycopg, "sqlite": query_sqlite}.get(BACKEND, query_duckdb)
    return query(SQL[name], *args)


def query_duckdb(sql: str, *args):
    cursor = getattr(local, "cursor", None)
    if cursor is None:
        cursor = local.cursor = duck.cursor()
    result = cursor.execute(sql, args)
    columns = [column[0] for column in result.description]
    return [dict(zip(columns, row)) for row in result.fetchall()]


def sqlite_connection():
    connection = getattr(local, "connection", None)
    if connection is None:
        import sqlite3

        mode = "rw" if DATA == "writable" else "ro"
        connection = sqlite3.connect(f"file:{DUCKDB_FILE}?mode={mode}", uri=True, isolation_level=None)
        local.connection = connection
    return connection


@lru_cache
def sqlite_sql(sql: str) -> str:
    """SQLite numbers its parameters ?1 and has no :: casts."""
    return re.sub(r"\$(\d+)", r"?\1", re.sub(r"::\w+", "", sql))


def query_sqlite(sql: str, *args):
    result = sqlite_connection().execute(sqlite_sql(sql), args)
    columns = [column[0] for column in result.description or []]
    return [dict(zip(columns, row)) for row in result.fetchall()]


@app.get("/plaintext", response_class=PlainTextResponse)
async def plaintext() -> str:
    return "Hello, World!"


@app.get("/json")
async def json_message() -> Message:
    return Message(message="Hello, World!")


@app.post("/items", status_code=201)
async def create_item(item: ItemIn) -> ItemOut:
    return ItemOut(name=item.name, price=item.price, quantity=item.quantity)


@app.get("/secure", dependencies=[Depends(require_key)])
async def secure() -> Secure:
    return Secure(ok=True)


@app.post("/notes", status_code=201)
async def create_note(note: NoteIn) -> NoteOut:
    return NoteOut(characters=len(note.note))


@app.post("/upload", status_code=201)
async def upload(file: UploadFile) -> UploadOut:
    return UploadOut(filename=file.filename, bytes=len(await file.read()))


@app.get("/events")
async def events() -> StreamingResponse:
    async def rows():
        for i in range(100):
            yield f"id: {i}\ndata: {Event(id=i, message='tick').model_dump_json()}\n\n"

    return StreamingResponse(rows(), media_type="text/event-stream")


if BACKEND in ("async", "mysql"):

    @app.get("/world/{id}")
    async def world(id: int) -> World:
        row = await pool.fetchrow(SQL["world"], id)
        if row is None:
            raise HTTPException(404, "Not Found")
        return World(**row)

    @app.get("/orders")
    async def orders(
        after: Annotated[int, Query(ge=0)], n: Annotated[int, Query(ge=1, le=5000)] = 20
    ) -> list[Order]:
        return [Order(**row) for row in await pool.fetch(SQL["orders"], after, n)]

    @app.get("/stats")
    async def stats(min_quantity: Annotated[int, Query(ge=0)] = 0) -> list[RegionStats]:
        return [RegionStats(**row) for row in await pool.fetch(SQL["stats"], min_quantity)]

    @app.post("/writes", status_code=201)
    async def write(body: WriteIn) -> WriteOut:
        return WriteOut(**await pool.fetchrow(SQL["write"], body.id, body.note))

else:

    @app.get("/world/{id}")
    def world(id: int) -> World:
        rows = fetch("world", id)
        if not rows:
            raise HTTPException(404, "Not Found")
        return World(**rows[0])

    @app.get("/orders")
    def orders(after: Annotated[int, Query(ge=0)], n: Annotated[int, Query(ge=1, le=5000)] = 20) -> list[Order]:
        return [Order(**row) for row in fetch("orders", after, n)]

    @app.get("/stats")
    def stats(min_quantity: Annotated[int, Query(ge=0)] = 0) -> list[RegionStats]:
        return [RegionStats(**row) for row in fetch("stats", min_quantity)]

    @app.post("/writes", status_code=201)
    def write(body: WriteIn) -> WriteOut:
        return WriteOut(**fetch("write", body.id, body.note)[0])


# The same list with compression, in an app of its own so the other routes do not pay for the middleware.
compressed = FastAPI()
compressed.add_middleware(GZipMiddleware, minimum_size=1024, compresslevel=6)
compressed.get("/orders")(orders)
app.mount("/gzip", compressed)
app.mount("/static", StaticFiles(directory=os.environ["STATIC_DIR"]))


def query_psycopg(sql: str, *args):
    with pool.connection() as con:
        named = {f"p{position}": arg for position, arg in enumerate(args, 1)}
        return con.execute(re.sub(r"\$(\d+)", r"%(p\1)s", sql), named, prepare=True).fetchall()


async def query_asyncpg(sql: str, *args):
    return [dict(row) for row in await pool.fetch(sql, *args)]


if DATA == "big":
    add_big_routes(app, query_duckdb)
elif DATA == "writable" and BACKEND == "sqlite":
    add_sqlite_writable_routes(app, query_sqlite, sqlite_connection)
elif DATA == "writable":
    add_writable_routes(app, query_duckdb)
elif BACKEND == "sqlite":
    add_data_routes(app, query_sqlite, [])
elif BACKEND == "mysql":
    add_data_routes(app, query_asyncpg, [])
elif BACKEND == "duckdb":
    add_data_routes(app, query_duckdb, DUCKDB_PAGES)
else:
    add_data_routes(app, query_asyncpg if BACKEND == "async" else query_psycopg, POSTGRES_PAGES)
