"""Routes over the richer data (seed_rich.sql, seed_big.sql, seed_writable.sql).

They match quackapi_data.sql, quackapi_data_pushdown.sql, quackapi_big.sql and quackapi_writable.sql one for one.
Each add_ function takes query(sql, *args), which returns rows as dicts. When it is a coroutine function the handlers
are async, otherwise they run in the thread pool, as FastAPI recommends for each kind of driver.
"""

import time as clock
from datetime import date, datetime, time
from decimal import Decimal
from inspect import iscoroutinefunction
from typing import Annotated, Any
from uuid import UUID

from fastapi import FastAPI, HTTPException, Query
from pydantic import BaseModel, Field, Json, create_model


class Account(BaseModel):
    id: int
    active: bool | None
    visits: int | None
    ledger: int | None
    balance: Decimal | None
    score: float | None
    opened: date | None
    updated_at: datetime | None
    seen_at: datetime | None
    alarm: time | None
    token: UUID | None
    avatar: str | None
    label: str | None


class Location(BaseModel):
    lat: float
    lon: float


class Address(BaseModel):
    street: str
    city: str
    location: Location


class Visit(BaseModel):
    seen_at: datetime
    page: str


class Customer(BaseModel):
    id: int
    name: str
    tier: str
    address: Address
    tags: list[str]
    preferences: dict[str, str | None]
    visits: list[Visit]
    settings: Json[Any]


class Text(BaseModel):
    id: int
    kind: str
    body: str
    characters: int
    bytes: int


class OrderDetail(BaseModel):
    id: int
    amount: float
    quantity: int
    customer_id: int
    name: str
    tier: str


class TierStats(BaseModel):
    tier: str
    orders: int
    quantity: int
    largest: float


class OrderLine(BaseModel):
    id: int
    region: str
    customer: str
    amount: float
    quantity: int
    note: str


class Vector(BaseModel):
    id: int
    embedding: list[float]


# 50 columns in the table's order: whole numbers n03, n06, ..., fractions x01, x04, ..., texts t02, t05, ...
Wide = create_model(
    "Wide",
    id=(int, ...),
    **{f"n{i:02}": (int, ...) for i in range(3, 50, 3)},
    **{f"x{i:02}": (float, ...) for i in range(1, 50, 3)},
    **{f"t{i:02}": (str, ...) for i in range(2, 50, 3)},
)

class Event(BaseModel):
    id: int
    customer_id: int
    amount: float
    digest: str


class StockLevel(BaseModel):
    quantity: int = Field(ge=0)


class Stock(BaseModel):
    id: int
    quantity: int


class Move(BaseModel):
    stock_id: int = Field(ge=1)
    change: int = Field(ge=-1000, le=1000)


class MoveIn(BaseModel):
    stock_id: int
    change: int


class Batch(BaseModel):
    moves: list[MoveIn]


class Added(BaseModel):
    Count: int  # DuckDB's own name for the number of rows an INSERT added


class MoveTotal(BaseModel):
    moves: int
    stock_ids: int | None
    changes: int | None


MOVES = (
    "SELECT count(*) AS moves, sum(stock_id)::BIGINT AS stock_ids, sum(change)::BIGINT AS changes FROM stock_moves"
)
PAGE = "WHERE id >= $1 ORDER BY id LIMIT $2"
ACCOUNTS = (
    "SELECT id, active, visits, ledger, balance, score, opened, updated_at, seen_at, alarm, token, "
    "{} AS avatar, label FROM accounts " + PAGE
)
VECTORS = f"SELECT id, embedding FROM vectors {PAGE}"
CUSTOMERS = f"SELECT id, name, tier, address, tags, preferences, visits, settings FROM customers {PAGE}"

# Every page route takes the same two parameters, so each is one row here: path, response model, statement.
PAGES = [
    ("/wide", Wide, f"SELECT * FROM wide {PAGE}"),
    ("/texts", Text, f"SELECT id, kind, body, characters, bytes FROM texts {PAGE}"),
    (
        "/order-details",
        OrderDetail,
        "SELECT o.id, o.amount, o.quantity, c.id AS customer_id, c.name, c.tier "
        "FROM orders o JOIN customers c ON c.name = o.customer WHERE o.id >= $1 ORDER BY o.id LIMIT $2",
    ),
]
# Bytes become base64 by another function in each database, and only DuckDB has the nested columns.
DUCKDB_PAGES = [("/accounts", Account, ACCOUNTS.format("to_base64(avatar)")), ("/customers", Customer, CUSTOMERS), ("/vectors", Vector, VECTORS)]
POSTGRES_PAGES = [("/accounts", Account, ACCOUNTS.format("encode(avatar, 'base64')"))]

TIERS = (
    "SELECT c.tier, count(*) AS orders, sum(o.quantity)::BIGINT AS quantity, max(o.amount) AS largest "
    "FROM orders o JOIN customers c ON c.name = o.customer WHERE o.quantity >= $1 GROUP BY c.tier ORDER BY c.tier"
)
SEARCH = (
    "SELECT id, region, customer, amount, quantity, note FROM orders "
    "WHERE ($1::VARCHAR IS NULL OR region = $1) AND amount >= $2 ORDER BY amount DESC, id LIMIT $3"
)
EXPORT = "SELECT id, region, customer, amount, quantity, note FROM orders ORDER BY id LIMIT $1"

AtLeastZero = Annotated[int, Query(ge=0)]
PageSize = Annotated[int, Query(ge=1, le=5000)]
ExportSize = Annotated[int, Query(ge=1, le=100000)]


def add_data_routes(app: FastAPI, query, own_pages: list) -> None:
    for path, model, sql in [*PAGES, *own_pages]:
        add_page(app, query, path, model, sql)

    if iscoroutinefunction(query):

        @app.get("/tiers")
        async def tiers(min_quantity: AtLeastZero = 0) -> list[TierStats]:
            return [TierStats(**row) for row in await query(TIERS, min_quantity)]

        @app.get("/export")
        async def export(n: ExportSize) -> list[OrderLine]:
            return [OrderLine(**row) for row in await query(EXPORT, n)]

        @app.get("/order-search")
        async def search(region: str | None = None, min_amount: float = 0, n: PageSize = 20) -> list[OrderLine]:
            return [OrderLine(**row) for row in await query(SEARCH, region, min_amount, n)]

    else:

        @app.get("/tiers")
        def tiers(min_quantity: AtLeastZero = 0) -> list[TierStats]:
            return [TierStats(**row) for row in query(TIERS, min_quantity)]

        @app.get("/export")
        def export(n: ExportSize) -> list[OrderLine]:
            return [OrderLine(**row) for row in query(EXPORT, n)]

        @app.get("/order-search")
        def search(region: str | None = None, min_amount: float = 0, n: PageSize = 20) -> list[OrderLine]:
            return [OrderLine(**row) for row in query(SEARCH, region, min_amount, n)]


def add_page(app: FastAPI, query, path: str, model: type[BaseModel], sql: str) -> None:
    if iscoroutinefunction(query):

        @app.get(path, name=path.strip("/"))
        async def page(after: AtLeastZero, n: PageSize = 20) -> list[model]:
            return [model(**row) for row in await query(sql, after, n)]

    else:

        @app.get(path, name=path.strip("/"))
        def page(after: AtLeastZero, n: PageSize = 20) -> list[model]:
            return [model(**row) for row in query(sql, after, n)]


def add_big_routes(app: FastAPI, query) -> None:
    @app.get("/events/{id}")
    def event(id: int) -> Event:
        return Event(**one(query("SELECT id, customer_id, amount, digest FROM events WHERE id = $1", id)))


def add_writable_routes(app: FastAPI, query) -> None:
    from duckdb import TransactionException

    def write(sql: str, *args):
        """Runs a write again while it loses to another one, for up to 5 seconds: what quackapi does by itself."""
        give_up = clock.monotonic() + 5
        while True:
            try:
                return query(sql, *args)
            except TransactionException:
                if clock.monotonic() > give_up:
                    raise HTTPException(409, "Conflict") from None
                clock.sleep(0.001)

    @app.get("/stock/{id}")
    def stock(id: int) -> Stock:
        return Stock(**one(query("SELECT id, quantity FROM stock WHERE id = $1", id)))

    @app.post("/stock-moves", status_code=201)
    def add_move(move: Move) -> Move:
        sql = "INSERT INTO stock_moves VALUES ($1, $2) RETURNING stock_id, change"
        return Move(**one(write(sql, move.stock_id, move.change)))

    @app.post("/stock-moves/batch", status_code=201)
    def add_moves(batch: Batch) -> Added:
        sql = (
            "INSERT INTO stock_moves SELECT move.stock_id, move.change "
            "FROM (SELECT UNNEST($1::STRUCT(stock_id INTEGER, change INTEGER)[]) AS move)"
        )
        return Added(**one(write(sql, [move.model_dump() for move in batch.moves])))

    @app.put("/stock/{id}")
    def set_stock(id: int, level: StockLevel) -> Stock:
        sql = "UPDATE stock SET quantity = $2 WHERE id = $1 RETURNING id, quantity"
        return Stock(**one(write(sql, id, level.quantity)))

    @app.delete("/stock/{id}", status_code=204)
    def remove_stock(id: int) -> None:
        write("DELETE FROM stock WHERE id = $1", id)

    @app.get("/stock-moves/total")
    def total_moves() -> MoveTotal:
        return MoveTotal(**one(query(MOVES)))

    # Not measured: the runner puts the tables back with these before each repeat.
    @app.post("/stock/refill")
    def refill_stock() -> Added:
        sql = (
            "INSERT INTO stock SELECT range::INTEGER, 0 FROM range(1, 2000001) "
            "WHERE range::INTEGER NOT IN (SELECT id FROM stock)"
        )
        return Added(**one(write(sql)))

    @app.delete("/stock-moves")
    def clear_moves() -> Added:
        return Added(**one(write("DELETE FROM stock_moves")))


def add_sqlite_writable_routes(app: FastAPI, query, connection) -> None:
    """add_writable_routes on SQLite. Writers wait for each other inside SQLite, so none has to try again."""

    @app.get("/stock/{id}")
    def stock(id: int) -> Stock:
        return Stock(**one(query("SELECT id, quantity FROM stock WHERE id = $1", id)))

    @app.post("/stock-moves", status_code=201)
    def add_move(move: Move) -> Move:
        sql = "INSERT INTO stock_moves VALUES ($1, $2) RETURNING stock_id, change"
        return Move(**one(query(sql, move.stock_id, move.change)))

    @app.post("/stock-moves/batch", status_code=201)
    def add_moves(batch: Batch) -> Added:
        rows = [(move.stock_id, move.change) for move in batch.moves]
        with connection() as con:
            con.execute("BEGIN IMMEDIATE")
            con.executemany("INSERT INTO stock_moves VALUES (?, ?)", rows)
        return Added(Count=len(rows))

    @app.put("/stock/{id}")
    def set_stock(id: int, level: StockLevel) -> Stock:
        sql = "UPDATE stock SET quantity = $2 WHERE id = $1 RETURNING id, quantity"
        return Stock(**one(query(sql, id, level.quantity)))

    @app.delete("/stock/{id}", status_code=204)
    def remove_stock(id: int) -> None:
        query("DELETE FROM stock WHERE id = $1", id)

    @app.get("/stock-moves/total")
    def total_moves() -> MoveTotal:
        return MoveTotal(**one(query(MOVES)))

    # Not measured: the runner puts the tables back with these before each repeat.
    @app.post("/stock/refill")
    def refill_stock() -> Added:
        sql = (
            "WITH RECURSIVE ids(id) AS (SELECT 1 UNION ALL SELECT id + 1 FROM ids WHERE id < 2000000) "
            "INSERT INTO stock SELECT id, 0 FROM ids WHERE id NOT IN (SELECT id FROM stock)"
        )
        return Added(Count=connection().execute(sql).rowcount)

    @app.delete("/stock-moves")
    def clear_moves() -> Added:
        return Added(Count=connection().execute("DELETE FROM stock_moves").rowcount)


def one(rows: list[dict]) -> dict:
    if not rows:
        raise HTTPException(404, "Not Found")
    return rows[0]
