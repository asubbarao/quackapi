import asyncio
from fastapi import FastAPI, Request
app = FastAPI()
@app.post("/api/{n}")
async def api(n: int, ms: int = 100):
    await asyncio.sleep(ms / 1000)
    return {"api": n, "value": n * n}
