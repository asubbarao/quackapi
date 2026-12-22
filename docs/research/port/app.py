"""The tickets service on FastAPI + Pydantic, kept as lean as a careful developer would write it.

Run:  TICKETS_API_KEY=... uvicorn app:app --port 8000
"""

import asyncio
import base64
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import time
import uuid
from contextlib import asynccontextmanager, closing
from datetime import datetime, timezone
from enum import Enum
from pathlib import Path
from typing import Annotated

from fastapi import Depends, FastAPI, HTTPException, Query, Request, Response
from fastapi.security import APIKeyHeader
from pydantic import BaseModel, Field

DB_PATH = os.environ.get("TICKETS_DB", "tickets.sqlite")
APP_DIR = Path(__file__).parent
KEYS = {hashlib.sha256(os.environ["TICKETS_API_KEY"].encode()).hexdigest(): "alice"}

SCHEMA = """
CREATE TABLE IF NOT EXISTS tickets (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    title TEXT NOT NULL,
    priority TEXT NOT NULL DEFAULT 'normal' CHECK (priority IN ('low', 'normal', 'high')),
    status TEXT NOT NULL DEFAULT 'open' CHECK (status IN ('open', 'in_progress', 'closed')),
    tags TEXT NOT NULL DEFAULT '[]',
    estimate_hours REAL,
    created_by TEXT NOT NULL,
    updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS exports (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    priority TEXT NOT NULL,
    status TEXT NOT NULL DEFAULT 'pending',
    attempts INTEGER NOT NULL DEFAULT 0,
    result TEXT,
    finished_at TEXT
);
CREATE TABLE IF NOT EXISTS audit (
    logged_at TEXT, request_id TEXT, who TEXT, method TEXT, path TEXT, status INTEGER, ms REAL
);
"""


# The request and response types, written a second time for the HTTP layer.
class Priority(str, Enum):
    low = "low"
    normal = "normal"
    high = "high"


class Status(str, Enum):
    open = "open"
    in_progress = "in_progress"
    closed = "closed"


class TicketCreate(BaseModel):
    title: str = Field(min_length=3, max_length=120)
    priority: Priority = Priority.normal
    tags: list[str] = []
    estimate_hours: float | None = Field(default=None, gt=0, le=1000)


class TicketPatch(BaseModel):
    status: Status | None = None
    priority: Priority | None = None


class Ticket(BaseModel):
    id: int
    title: str
    priority: Priority
    status: Status
    tags: list[str]
    estimate_hours: float | None
    created_by: str
    updated_at: datetime


class ExportRequest(BaseModel):
    priority: Priority = Priority.normal


class Export(BaseModel):
    id: int
    status: str
    result: dict | None = None


class Classification(BaseModel):
    id: int
    label: str
    words: int


def connect() -> sqlite3.Connection:
    db = sqlite3.connect(DB_PATH, timeout=5, isolation_level=None, check_same_thread=False)
    db.row_factory = sqlite3.Row
    return db


def get_db():
    with closing(connect()) as db:
        yield db


def now() -> str:
    return datetime.now(timezone.utc).isoformat()


def to_ticket(row: sqlite3.Row) -> Ticket:
    return Ticket(**{**dict(row), "tags": json.loads(row["tags"])})


def to_export(row: sqlite3.Row) -> Export:
    return Export(id=row["id"], status=row["status"], result=row["result"] and json.loads(row["result"]))


def current_user(request: Request, key: Annotated[str, Depends(APIKeyHeader(name="X-API-Key"))]) -> str:
    user = KEYS.get(hashlib.sha256(key.encode()).hexdigest())
    if user is None:
        raise HTTPException(status_code=401, detail="Not authenticated")
    request.state.user = user
    return user


Db = Annotated[sqlite3.Connection, Depends(get_db)]
User = Annotated[str, Depends(current_user)]


def run_exports() -> None:
    with closing(connect()) as db:
        claimed = db.execute(
            "UPDATE exports SET status = 'running', attempts = attempts + 1 "
            "WHERE id IN (SELECT id FROM exports WHERE status = 'pending' LIMIT 10) RETURNING id, priority"
        ).fetchall()
        for job in claimed:
            row = db.execute(
                "SELECT count(*) AS tickets, coalesce(sum(estimate_hours), 0) AS hours FROM tickets WHERE priority = ?",
                (job["priority"],),
            ).fetchone()
            db.execute(
                "UPDATE exports SET status = 'done', result = ?, finished_at = ? WHERE id = ?",
                (json.dumps(dict(row)), now(), job["id"]),
            )


def close_stale() -> None:
    with closing(connect()) as db:
        db.execute(
            "UPDATE tickets SET status = 'closed', updated_at = ? "
            "WHERE status <> 'closed' AND julianday('now') - julianday(updated_at) > 30",
            (now(),),
        )


async def every(seconds: float, job) -> None:
    while True:
        await asyncio.sleep(seconds)
        try:
            await asyncio.to_thread(job)
        except Exception as error:  # keep the loop alive; a real service would log and alert
            print(f"{job.__name__} failed: {error}", file=sys.stderr)


@asynccontextmanager
async def lifespan(app: FastAPI):
    with closing(connect()) as db:
        db.execute("PRAGMA journal_mode = WAL")
        db.executescript(SCHEMA)
    loops = [asyncio.create_task(every(1, run_exports)), asyncio.create_task(every(300, close_stale))]
    yield
    for loop in loops:
        loop.cancel()


app = FastAPI(title="tickets", lifespan=lifespan)


@app.middleware("http")
async def request_id_and_audit(request: Request, call_next):
    request_id, started = str(uuid.uuid4()), time.perf_counter()
    response = await call_next(request)
    response.headers["X-Request-Id"] = request_id
    elapsed_ms = (time.perf_counter() - started) * 1000
    row = (now(), request_id, getattr(request.state, "user", None), request.method, request.url.path,
           response.status_code, elapsed_ms)
    with closing(connect()) as db:
        db.execute("INSERT INTO audit VALUES (?, ?, ?, ?, ?, ?, ?)", row)
    return response


@app.post("/tickets", status_code=201)
def ticket_create(body: TicketCreate, db: Db, user: User) -> Ticket:
    row = db.execute(
        "INSERT INTO tickets (title, priority, tags, estimate_hours, created_by, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?) RETURNING *",
        (body.title, body.priority.value, json.dumps(body.tags), body.estimate_hours, user, now()),
    ).fetchone()
    return to_ticket(row)


@app.get("/tickets")
def ticket_list(
    db: Db,
    user: User,
    status: Status | None = None,
    limit: Annotated[int, Query(ge=1, le=100)] = 20,
    offset: Annotated[int, Query(ge=0)] = 0,
) -> list[Ticket]:
    rows = db.execute(
        "SELECT * FROM tickets WHERE ?1 IS NULL OR status = ?1 ORDER BY id LIMIT ?2 OFFSET ?3",
        (status and status.value, limit, offset),
    ).fetchall()
    return [to_ticket(row) for row in rows]


@app.get("/tickets/{id}")
def ticket_get(id: int, db: Db, user: User) -> Ticket:
    row = db.execute("SELECT * FROM tickets WHERE id = ?", (id,)).fetchone()
    if row is None:
        raise HTTPException(status_code=404, detail="Not Found")
    return to_ticket(row)


@app.patch("/tickets/{id}")
def ticket_patch(id: int, body: TicketPatch, db: Db, user: User) -> Ticket:
    row = db.execute(
        "UPDATE tickets SET status = coalesce(?, status), priority = coalesce(?, priority), updated_at = ? "
        "WHERE id = ? RETURNING *",
        (body.status and body.status.value, body.priority and body.priority.value, now(), id),
    ).fetchone()
    if row is None:
        raise HTTPException(status_code=404, detail="Not Found")
    return to_ticket(row)


@app.delete("/tickets/{id}", status_code=204)
def ticket_delete(id: int, db: Db, user: User) -> Response:
    if db.execute("DELETE FROM tickets WHERE id = ? RETURNING id", (id,)).fetchone() is None:
        raise HTTPException(status_code=404, detail="Not Found")
    return Response(status_code=204)


@app.post("/exports", status_code=202)
def export_start(db: Db, user: User, body: ExportRequest = ExportRequest()) -> Export:
    row = db.execute("INSERT INTO exports (priority) VALUES (?) RETURNING *", (body.priority.value,)).fetchone()
    return to_export(row)


@app.get("/exports/{id}")
def export_get(id: int, db: Db, user: User) -> Export:
    row = db.execute("SELECT * FROM exports WHERE id = ?", (id,)).fetchone()
    if row is None:
        raise HTTPException(status_code=404, detail="Not Found")
    return to_export(row)


@app.post("/tickets/{id}/classify")
def ticket_classify(id: int, db: Db, user: User) -> Classification:
    row = db.execute("SELECT title FROM tickets WHERE id = ?", (id,)).fetchone()
    if row is None:
        raise HTTPException(status_code=404, detail="Not Found")
    encoded = base64.b64encode(row["title"].encode()).decode()
    done = subprocess.run(
        [sys.executable, str(APP_DIR / "classify.py"), encoded], capture_output=True, text=True, timeout=10, check=True
    )
    return Classification(id=id, **json.loads(done.stdout))
