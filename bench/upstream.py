"""The other service that the 'upstream' servers call: a stand-in for a slow API and for an LLM.

A plain HTTP/1.1 server on asyncio and uvloop, so that waiting requests cost it next to nothing and it is never the limit.
Its answers depend on the request alone. Usage: python upstream.py PORT

  GET  /version            the checksum of this file, so that upstream.sh can tell an old copy
  GET  /slow?id=7&ms=50    {"id":7,"ok":true} after ms milliseconds
  POST /api/embeddings     768 numbers after 20 ms, like Ollama
  POST /api/generate       a short text after 200 ms, like Ollama. The model "broken" answers 500
"""

import asyncio
import hashlib
import json
import sys
from urllib.parse import parse_qs, urlsplit

import uvloop

VERSION = hashlib.sha256(open(__file__, "rb").read()).hexdigest().encode()
VECTOR = [((i * 7919) % 20011) / 20011 - 0.5 for i in range(768)]
EMBEDDING = json.dumps({"embedding": VECTOR}).encode()


def answer(path: str, body: bytes) -> tuple[int, float, bytes]:
    """Status, delay in seconds and body."""
    url = urlsplit(path)
    if url.path == "/version":
        return 200, 0, VERSION
    if url.path == "/slow":
        query = {name: int(values[0]) for name, values in parse_qs(url.query).items()}
        return 200, query["ms"] / 1000, json.dumps({"id": query["id"], "ok": True}).encode()
    if url.path == "/api/embeddings":
        return 200, 0.02, EMBEDDING
    if url.path == "/api/generate":
        asked = json.loads(body)
        if asked["model"] == "broken":
            return 500, 0, b'{"error":"model failed"}'
        words = asked["options"]["num_predict"]
        text = {"model": asked["model"], "response": " ".join(["word"] * words), "eval_count": words, "done": True}
        return 200, 0.2, json.dumps(text).encode()
    return 404, 0, b'{"error":"not found"}'


class Connection(asyncio.Protocol):
    def connection_made(self, transport):
        self.transport, self.data = transport, b""

    def data_received(self, data):
        self.data += data
        while (end := self.data.find(b"\r\n\r\n")) >= 0:
            head = self.data[:end].decode("latin-1").split("\r\n")
            size = next((int(line.split(":")[1]) for line in head[1:] if line.lower().startswith("content-length:")), 0)
            if len(self.data) < end + 4 + size:
                return
            body, self.data = self.data[end + 4 : end + 4 + size], self.data[end + 4 + size :]
            status, delay, content = answer(head[0].split(" ")[1], body)
            reply = b"HTTP/1.1 %d OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n%b" % (
                status,
                len(content),
                content,
            )
            asyncio.get_running_loop().call_later(delay, self.reply, reply)

    def reply(self, content):
        if not self.transport.is_closing():
            self.transport.write(content)


async def main():
    server = await asyncio.get_running_loop().create_server(Connection, "127.0.0.1", int(sys.argv[1]), backlog=4096)
    await server.serve_forever()


uvloop.run(main())
