"""FastAPI's side of quackapi_upstream.sql: routes that call another service (upstream.py) and wait for it.

Async handlers and one aiohttp client per process. httpx is the usual choice, but with hundreds of calls at once it was several times slower
than aiohttp here, and FastAPI should not lose because of its client. With LOG_DB, every answer of the LLM is
written to a DuckDB file before the client gets its own, so that no logged call is lost.
"""

import asyncio
import json
import os
from contextlib import asynccontextmanager
from typing import Annotated

import aiohttp
import duckdb
from fastapi import FastAPI, HTTPException, Query, status
from fastapi.concurrency import run_in_threadpool
from pydantic import BaseModel, Field

UPSTREAM = "http://127.0.0.1:9790"
LOG_DB = os.environ.get("LOG_DB")


@asynccontextmanager
async def lifespan(app: FastAPI):
    if LOG_DB:
        app.state.log = duckdb.connect(LOG_DB, config={"threads": 1})
        app.state.log.execute(
            "CREATE TABLE IF NOT EXISTS llm_calls (api VARCHAR, model VARCHAR, prompt VARCHAR, answer VARCHAR)"
        )
    connections = aiohttp.TCPConnector(limit=0)
    async with aiohttp.ClientSession(
        UPSTREAM, connector=connections, timeout=aiohttp.ClientTimeout(30)
    ) as app.state.client:
        yield


app = FastAPI(lifespan=lifespan)


class Fanout(BaseModel):
    n: int
    sum_ids: int


class Question(BaseModel):
    model: str = Field(min_length=1, max_length=100)
    prompt: str = Field(min_length=1, max_length=10000)
    num_predict: int = Field(default=16, ge=1, le=1000)


class Text(BaseModel):
    model: str = Field(min_length=1, max_length=100)
    prompt: str = Field(min_length=1, max_length=10000)


class Answer(BaseModel):
    response: str
    out_tokens: int


class Dimensions(BaseModel):
    dims: int


async def call(method: str, path: str, **options) -> str:
    try:
        async with app.state.client.request(method, path, **options) as answer:
            answer.raise_for_status()
            return await answer.text()
    except (aiohttp.ClientError, TimeoutError) as error:
        raise HTTPException(status.HTTP_502_BAD_GATEWAY, "The other service failed") from error


async def keep(api: str, model: str, prompt: str, answer: str) -> None:
    def write():
        app.state.log.cursor().execute("INSERT INTO llm_calls VALUES (?, ?, ?, ?)", [api, model, prompt, answer])

    if LOG_DB:
        await run_in_threadpool(write)


@app.get("/ready")
async def ready() -> dict[str, bool]:
    return {"ready": True}


@app.get("/fanout")
async def fanout(n: Annotated[int, Query(ge=1, le=64)] = 10, ms: Annotated[int, Query(ge=0, le=30000)] = 50) -> Fanout:
    answers = await asyncio.gather(*[call("GET", f"/slow?ms={ms}&id={i}") for i in range(n)])
    return Fanout(n=n, sum_ids=sum(json.loads(answer)["id"] for answer in answers))


@app.post("/llm/ask")
async def ask(question: Question) -> Answer:
    asked = {
        "model": question.model,
        "prompt": question.prompt,
        "stream": False,
        "options": {"num_predict": question.num_predict},
    }
    answer = await call("POST", "/api/generate", json=asked)
    await keep("generate", question.model, question.prompt, answer)
    said = json.loads(answer)
    return Answer(response=said["response"], out_tokens=said["eval_count"])


@app.post("/llm/embed")
async def embed(text: Text) -> Dimensions:
    answer = await call("POST", "/api/embeddings", json={"model": text.model, "prompt": text.prompt})
    await keep("embeddings", text.model, text.prompt, answer)
    return Dimensions(dims=len(json.loads(answer)["embedding"]))


if LOG_DB:

    class Log(BaseModel):
        calls: int
        prompts: int
        characters: int

    @app.delete("/llm/log")
    def clear_log() -> dict[str, int]:
        return {"Count": app.state.log.cursor().execute("DELETE FROM llm_calls").fetchone()[0]}

    @app.get("/llm/log")
    def count_log() -> Log:
        counted = (
            "SELECT count(answer), count(DISTINCT prompt), coalesce(sum(length(answer)), 0)::BIGINT FROM llm_calls"
        )
        calls, prompts, characters = app.state.log.cursor().execute(counted).fetchone()
        return Log(calls=calls, prompts=prompts, characters=characters)
