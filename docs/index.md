# quackapi documentation

New here? Start with the [quickstart](../README.md#quickstart), then the
[orders example](../examples/orders/README.md), then the first guide below.

## Guides

**Build an API**

1. [Routes, parameters and validation errors](guide/routes-and-params.md)
2. [Request bodies: JSON, forms, file uploads](guide/request-bodies.md)
3. [Response formats: JSON, CSV, Parquet, Arrow, HTML](guide/response-formats.md)
4. [Headers, cookies, redirects and status codes](guide/headers-cookies-redirects.md)
5. [A whole API from one table](guide/table-api.md)
6. [Groups: a shared prefix and sign-in](guide/groups.md)
7. [Long lists, one page at a time](guide/pagination.md)
8. [OpenAPI and the `/docs` page](guide/openapi.md)
9. [GraphQL over chosen tables](guide/graphql-v0.md)

**Control who sees what**

10. [Sign-in by API key, JWT, or Google, Okta and similar](guide/auth.md)
11. [API keys: scopes, expiry, quotas, rotating and revoking](guide/api-keys.md)
12. [Row access and masking policies](guide/policies.md)
13. [SQL before and after each request](MIDDLEWARE.md)

**Go beyond request and answer**

14. [Live updates: event streams and WebSockets](guide/stream.md)
15. [Background jobs](guide/queue.md)
16. [Routes that also run on a schedule](guide/scheduled-routes.md)
17. [Endpoints that run the SQL they are sent](guide/sql-over-http.md)
18. [Routes as tools for AI assistants (MCP)](guide/mcp-tools.md)
19. [Calling other services](curl_httpfs.md)
20. [Data from Postgres](guide/postgres.md)
21. [Recipes with other DuckDB extensions](guide/extension-composition.md)

**Run it**

22. [Install](guide/install.md)
23. [Running a server](guide/running-a-server.md)
24. [The admin page](guide/admin-page.md)
25. [SQL when a server starts and stops](guide/hooks.md)
26. [Monitoring: slow requests, metrics and traces](guide/monitoring.md)
27. [Docker](guide/docker.md)
28. [HTTPS](guide/https.md)
29. [Keeping your API after a restart](guide/after-a-restart.md)
30. [Catching breaking changes before you ship them](guide/catch-breaking-changes.md)
31. [Cached answers](guide/cache.md)
32. [Running the server fast](guide/performance.md)
33. [Limits on time, size and memory](RESOURCE_LIMITS.md)
34. [Compression](guide/compression.md)
35. [Static files](guide/static-files.md)
36. [Logging the SQL that runs](../QUERY_LOGGING.md)

## Reference

- [Every `CREATE` statement](reference/ddl.md)
- [Every function and setting](reference/functions.md)

## Coming from FastAPI

- [Compared with FastAPI: both run, side by side, and each feature's equivalent](fastapi-parity.md)
- [Moving over one route at a time, with the old app still running](guide/from-fastapi.md)
- [Reading routes and models out of existing code](from-fastapi.md)
- [Validation compared with Pydantic](PYDANTIC_PARITY.md)

## About the project

- [What is built and what is not](FEATURE_STATUS.md)
- [Roadmap](ROADMAP.md)
- [Changelog](../CHANGELOG.md) and [upgrading to 0.2.0](MIGRATION.md)
- [Benchmarks](../bench/README.md)
- [Why some functions are built in when another extension has them](EXTENSION_OVERLAP.md)
- [Archive of dated notes](archive/README.md)
