"""The shop that app.sql builds with Quackapi, as an idiomatic FastAPI app over the same DuckDB engine."""

import hashlib
import hmac
import json
import os
import time
from contextlib import asynccontextmanager
from datetime import date
from decimal import Decimal
from enum import Enum
from typing import Annotated

import duckdb
import jwt
from fastapi import (
    BackgroundTasks,
    Body,
    Cookie,
    Depends,
    FastAPI,
    Form,
    HTTPException,
    Query,
    Request,
    Response,
    Security,
    UploadFile,
    WebSocket,
    WebSocketDisconnect,
)
from fastapi.middleware.cors import CORSMiddleware
from fastapi.exception_handlers import http_exception_handler
from fastapi.middleware.gzip import GZipMiddleware
from fastapi.middleware.trustedhost import TrustedHostMiddleware
from fastapi.responses import HTMLResponse, StreamingResponse
from fastapi.security import (
    APIKeyHeader,
    HTTPBasic,
    HTTPBasicCredentials,
    OAuth2PasswordBearer,
    OAuth2PasswordRequestForm,
)
from pydantic import BaseModel, ConfigDict, Field
from starlette.exceptions import HTTPException as StarletteHTTPException
from shop_graphql import graphql_router


class Genre(str, Enum):
    fiction = "fiction"
    science = "science"
    poetry = "poetry"


class NewBook(BaseModel):
    title: str = Field(min_length=1)
    isbn: str = Field(pattern="^[0-9]{13}$")
    genre: Genre
    price: Decimal = Field(ge=0, max_digits=8, decimal_places=2)
    published: date | None = None


class OrderItem(BaseModel):
    book: int
    quantity: int


class Order(BaseModel):
    customer: str
    items: list[OrderItem]


class Book(NewBook):
    id: int


class Loan(BaseModel):
    model_config = ConfigDict(extra="forbid")

    id: int
    reader: str
    books: list[int] = Field(min_length=1)


def hash_password(password: str, salt: bytes) -> bytes:
    return hashlib.pbkdf2_hmac("sha256", password.encode(), salt, 600_000)


SALT = os.urandom(16)
USERS = {"ann": hash_password("correct horse", SALT)}
SENT_MAIL: list[str] = []
database = duckdb.connect(":memory:")


@asynccontextmanager
async def lifespan(app: FastAPI):
    database.execute(
        """
        CREATE SEQUENCE book_ids START 1;
        CREATE TABLE books (
          id INTEGER PRIMARY KEY DEFAULT nextval('book_ids'),
          title VARCHAR NOT NULL,
          isbn VARCHAR UNIQUE,
          genre VARCHAR,
          price DECIMAL(8, 2) CHECK (price >= 0),
          published DATE
        );
        INSERT INTO books (title, isbn, genre, price, published) VALUES
          ('Dune', '9780441013593', 'fiction', 9.99, '1965-08-01'),
          ('Cosmos', '9780345539434', 'science', 14.50, '1980-10-12');
        CREATE TABLE loans (id INTEGER PRIMARY KEY, reader VARCHAR);
        CREATE TABLE loan_books (loan INTEGER, book INTEGER REFERENCES books (id));
        """
    )
    app.include_router(graphql_router(database))
    yield


app = FastAPI(title="Shop", lifespan=lifespan)
app.add_middleware(CORSMiddleware, allow_origins=["https://shop.example"], allow_methods=["*"])
app.add_middleware(GZipMiddleware, minimum_size=1024)
app.add_middleware(TrustedHostMiddleware, allowed_hosts=["127.0.0.1", "localhost"])


def cursor():
    with database.cursor() as connection:
        yield connection


Database = Annotated[duckdb.DuckDBPyConnection, Depends(cursor)]
api_key = APIKeyHeader(name="X-API-Key")


def staff(key: Annotated[str, Security(api_key)]) -> str:
    if not hmac.compare_digest(key, "staff-key"):
        raise HTTPException(401, "Invalid API key")
    return "sam"


def rows(connection) -> list[dict]:
    names = [column[0] for column in connection.description]
    return [dict(zip(names, row)) for row in connection.fetchall()]


@app.get("/books", tags=["books"], summary="List books")
def list_books(
    connection: Database,
    genre: Annotated[list[Genre] | None, Query()] = None,
    since: date | None = None,
    limit: Annotated[int, Query(ge=1, le=100)] = 10,
) -> list[Book]:
    return rows(
        connection.execute(
            """SELECT * FROM books
               WHERE ($genre IS NULL OR list_contains($genre, genre))
                 AND ($since::DATE IS NULL OR published >= $since::DATE)
               ORDER BY id LIMIT $limit""",
            {"genre": genre and [value.value for value in genre], "since": since, "limit": limit},
        )
    )


@app.get("/books/{id}", tags=["books"])
def get_book(id: int, connection: Database) -> Book:
    found = rows(connection.execute("SELECT * FROM books WHERE id = $id", {"id": id}))
    if not found:
        raise HTTPException(404, f"No book {id}")
    return found[0]


@app.post("/books", status_code=201, tags=["books"])
def add_book(book: NewBook, connection: Database, response: Response) -> Book:
    try:
        connection.execute(
            """INSERT INTO books (title, isbn, genre, price, published)
               VALUES ($title, $isbn, $genre, $price, $published) RETURNING *""",
            book.model_dump() | {"genre": book.genre.value},
        )
    except duckdb.ConstraintException as error:
        raise HTTPException(409, str(error)) from error
    added = rows(connection)[0]
    response.headers["Location"] = f"/books/{added['id']}"
    return added


@app.delete("/books/{id}", status_code=204)
def delete_book(id: int, connection: Database, user: Annotated[str, Depends(staff)]) -> None:
    connection.execute("DELETE FROM books WHERE id = $id", {"id": id})


@app.post("/orders", tags=["books"])
def order_books(order: Order) -> dict[str, int]:
    total = sum(item.quantity for item in order.items)
    if not 1 <= total <= 100:
        raise HTTPException(422, "Order 1 to 100 books")
    return {"books": total}


@app.post("/login")
def login(name: Annotated[str, Form()], password: Annotated[str, Form()]) -> dict[str, str]:
    known = USERS.get(name)
    if known is None or not hmac.compare_digest(known, hash_password(password, SALT)):
        raise HTTPException(401, "Wrong name or password", {"WWW-Authenticate": "Basic"})
    return {"message": f"welcome {name}"}


@app.get("/export.csv")
def export(connection: Database, rows: int = 10) -> StreamingResponse:
    def lines():
        with database.cursor() as reader:
            reader.execute(
                "SELECT i AS id, 'Book ' || i AS title, i % 100 AS price FROM range($rows) t(i)", {"rows": rows}
            )
            yield "id,title,price\n"
            while batch := reader.fetchmany(2048):
                yield "".join(f"{id},{title},{price}\n" for id, title, price in batch)

    return StreamingResponse(lines(), media_type="text/csv")


@app.post("/upload")
async def upload(file: UploadFile) -> dict[str, str | int]:
    return {"name": file.filename or "", "size": len(await file.read())}


@app.post("/signup", status_code=202)
def signup(address: Annotated[str, Form()], tasks: BackgroundTasks) -> dict[str, bool]:
    tasks.add_task(SENT_MAIL.append, address)
    return {"queued": True}


@app.get("/page", response_class=HTMLResponse)
def page() -> str:
    return "<h1>Books</h1>"


@app.get("/visit")
def visit(response: Response, seen: Annotated[str, Cookie()] = "no") -> list[dict[str, str]]:
    response.set_cookie("seen", "yes", httponly=True)
    return [{"seen": seen}]


@app.get("/files/{name:path}")
def files(name: str) -> dict[str, str]:
    return {"name": name}


@app.get("/slow")
def slow(connection: Database) -> dict[str, int]:
    connection.execute("SELECT count(*) AS n FROM range(100000000000) t(i) WHERE hash(i) = 1")
    return rows(connection)[0]


@app.get("/prices")
def prices(connection: Database) -> StreamingResponse:
    found = rows(connection.execute("SELECT id, price FROM books WHERE id <= 2 ORDER BY id"))
    events = (f"id: {row['id']}\ndata: {json.dumps(row, default=float)}\n\n" for row in found)
    return StreamingResponse(events, media_type="text/event-stream")


@app.websocket("/echo")
async def echo(socket: WebSocket) -> None:
    await socket.accept()
    try:
        while True:
            await socket.send_json({"said": (await socket.receive_text()).upper()})
    except WebSocketDisconnect:
        pass


@app.post("/loans", status_code=201, tags=["books"])
def lend(loan: Loan, connection: Database) -> dict[str, int]:
    connection.begin()
    try:
        connection.execute("INSERT INTO loans VALUES ($id, $reader)", {"id": loan.id, "reader": loan.reader})
        connection.execute("INSERT INTO loan_books SELECT $id, unnest($books)", {"id": loan.id, "books": loan.books})
        connection.commit()
    except duckdb.ConstraintException as error:
        connection.rollback()
        raise HTTPException(409, str(error)) from error
    return {"id": loan.id, "books": len(loan.books)}


@app.get("/loans")
def loans(connection: Database) -> dict[str, int]:
    return rows(connection.execute("SELECT count(*) AS loans FROM loans"))[0]


@app.post("/photos")
async def photos(photos: Annotated[list[UploadFile], Field(max_length=3)]) -> dict[str, list[str] | int]:
    return {"names": [photo.filename or "" for photo in photos], "size": sum(photo.size or 0 for photo in photos)}


def signed_in(credentials: Annotated[HTTPBasicCredentials, Depends(HTTPBasic())]) -> str:
    known = USERS.get(credentials.username)
    if known is None or not hmac.compare_digest(known, hash_password(credentials.password, SALT)):
        raise HTTPException(401, "Wrong name or password", {"WWW-Authenticate": "Basic"})
    return credentials.username


@app.get("/me")
def me(name: Annotated[str, Depends(signed_in)]) -> dict[str, str]:
    return {"name": name}


SECRET = os.urandom(32)
bearer = OAuth2PasswordBearer(tokenUrl="token", auto_error=False)


@app.post("/token")
def token(form: Annotated[OAuth2PasswordRequestForm, Depends()]) -> dict[str, str]:
    known = USERS.get(form.username)
    if known is None or not hmac.compare_digest(known, hash_password(form.password, SALT)):
        raise HTTPException(401, "Wrong name or password")
    claims = {"sub": form.username, "exp": int(time.time()) + 3600}
    return {"access_token": jwt.encode(claims, SECRET, algorithm="HS256"), "token_type": "bearer"}


@app.get("/hello")
def hello(token: Annotated[str | None, Depends(bearer)]) -> dict[str, str]:
    if token is None:
        return {"message": "hello stranger"}
    try:
        return {"message": "hello " + jwt.decode(token, SECRET, algorithms=["HS256"])["sub"]}
    except jwt.InvalidTokenError as error:
        raise HTTPException(401, "Invalid token", {"WWW-Authenticate": "Bearer"}) from error


@app.post("/count")
def count(upto: Annotated[int, Body(embed=True)]) -> StreamingResponse:
    events = (f"event: tick\ndata: {json.dumps({'n': n})}\n\n" for n in range(upto))
    return StreamingResponse(events, media_type="text/event-stream")


@app.get("/partner")
def partner() -> dict[str, str]:
    return {"partner": "yes"}


@app.exception_handler(StarletteHTTPException)
async def nothing_here(request: Request, error: StarletteHTTPException) -> Response:
    if error.status_code == 404 and request.headers.get("accept") == "text/html":
        return HTMLResponse("<h1>Nothing here</h1>", 404)
    return await http_exception_handler(request, error)
