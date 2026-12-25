"""Conduit, the RealWorld blogging API (https://docs.realworld.show), as a FastAPI app.

uvicorn app.main:app --port 9000
"""

from contextlib import asynccontextmanager

from fastapi import FastAPI, Request
from fastapi.exceptions import RequestValidationError
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import JSONResponse
from starlette.exceptions import HTTPException

from .database import Base, engine
from .routers import articles, comments, profiles, users


@asynccontextmanager
async def lifespan(app: FastAPI):
    Base.metadata.create_all(engine)
    yield


app = FastAPI(title="Conduit", version="1.0.0", lifespan=lifespan)
app.add_middleware(CORSMiddleware, allow_origins=["*"], allow_methods=["*"], allow_headers=["*"])
for module in (users, profiles, articles, comments):
    app.include_router(module.router, prefix="/api")


# Conduit's clients expect {"errors": {"<field>": ["<what is wrong>"]}} for every failure.


@app.exception_handler(HTTPException)
async def http_error(request: Request, exc: HTTPException) -> JSONResponse:
    errors = exc.detail if isinstance(exc.detail, dict) else {"detail": [exc.detail]}
    return JSONResponse({"errors": errors}, exc.status_code, exc.headers)


@app.exception_handler(RequestValidationError)
async def validation_error(request: Request, exc: RequestValidationError) -> JSONResponse:
    errors: dict[str, list[str]] = {}
    for error in exc.errors():
        # ("body", "article", "title") -> article.title; positions in lists are left out
        field = ".".join(part for part in error["loc"][1:] if isinstance(part, str))
        errors.setdefault(field or "body", []).append(error["msg"])
    return JSONResponse({"errors": errors}, 422)
