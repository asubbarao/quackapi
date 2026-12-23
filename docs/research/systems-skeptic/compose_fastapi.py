import asyncio
import json
from typing import Annotated

import httpx
from fastapi import FastAPI, Query
from pydantic import BaseModel

app = FastAPI()
client = httpx.AsyncClient()


class Report(BaseModel):
    path: str
    write_status: int
    rows_on_disk: int
    total: int


async def call(i: int) -> dict:
    r = await client.post(f"http://127.0.0.1:8050/api/{i}?ms=100", json={})
    return {"api": i, "status": r.status_code, "value": r.json()["value"]}


@app.post("/report/{run}", response_model=list[Report])
async def report(run: int, n: Annotated[int, Query(ge=1, le=50)] = 10):
    rows = await asyncio.gather(*(call(i) for i in range(n)))
    path = f"work/fa-report-{run}.json"

    def write_and_check():
        with open(path, "w") as f:
            for row in rows:
                f.write(json.dumps(row) + "\n")
        with open(path) as f:
            back = [json.loads(line) for line in f]
        return len(back), sum(r["value"] for r in back)

    count, total = await asyncio.to_thread(write_and_check)
    return [Report(path=path, write_status=200, rows_on_disk=count, total=total)]
