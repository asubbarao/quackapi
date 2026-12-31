# Archive

Dated notes, kept for the evidence and ideas in them. They describe the project on the day they were written, not
as it is now. For that, read [what is built and what is not](../FEATURE_STATUS.md).

| Note | What is still useful in it |
|---|---|
| [What FastAPI users ask for: features](FASTAPI_FEATURE_DEMAND.md) (2026-09-07) | Designs that are not built: checking a response against a schema, reusable parameter sets, start and stop hooks. Links to the FastAPI discussions behind each. |
| [What FastAPI users ask for: connections and production](FASTAPI_TRANSPORT_DEMAND.md) (2026-09-17) | The same for streaming, sign-in, WebSockets and deployment, with a test proposed for each. |
| [Security and robustness review](REVIEW_2026_09_07.md) (2026-09-07) | The defects found, how each was reproduced, and what fixed it. JWT issuer, audience and key rotation are still open. |
| [Slow answers when a route calls an LLM](LLM_GATEWAY.md) (2026-09-17) | Why a route that waits for another service needs as many workers as clients, with measurements. |
| [Postgres under many clients](PG_ATTACH_CONCURRENCY.md) (2026-07-29, cause added 2026-12-23) | How DuckDB's Postgres connection pool behaves, and what held it back. |
