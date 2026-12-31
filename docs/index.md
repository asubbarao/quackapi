# quackapi documentation

New here? Start with the [quickstart](../README.md#quickstart), then the
[orders example](../examples/orders/README.md), then the first guide below.

Larger examples: an [online shop API](../examples/shop/README.md), a [team chat](../examples/chat/README.md) with web
pages and live updates, and a [FastAPI app next to its port](../examples/from-fastapi/README.md).
[Replaying what AI agents asked](../examples/agent-replay/README.md) checks a change of your tools against past calls.
[Is it the SQL or the network?](../examples/browser-timing/README.md) puts the browser's wait beside the server's time.

## Guides

**Build an API**

1. [Routes, parameters and validation errors](guide/routes-and-params.md)
2. [Request bodies: JSON, forms, file uploads](guide/request-bodies.md)
3. [Response formats: JSON, CSV, Parquet, Arrow, HTML](guide/response-formats.md)
4. [Headers, cookies, redirects and status codes](guide/headers-cookies-redirects.md)
5. [HTML pages, templates and forms](guide/html-pages.md)
6. [A whole API from one table](guide/table-api.md)
7. [Groups: a shared prefix and sign-in](guide/groups.md)
8. [Long lists, one page at a time](guide/pagination.md)
9. [OpenAPI and the `/docs` page](guide/openapi.md)
10. [GraphQL over chosen tables](guide/graphql.md)

**Control who sees what**

11. [Sign-in by API key, JWT, or Google, Okta and similar](guide/auth.md)
12. [API keys: scopes, expiry, quotas, rotating and revoking](guide/api-keys.md)
13. [Row access and masking policies](guide/policies.md)
14. [SQL before and after each request](MIDDLEWARE.md)

**Go beyond request and answer**

15. [Live updates: event streams and WebSockets](guide/stream.md)
16. [Long requests as background jobs](guide/background-jobs.md)
17. [Repeating a request safely](guide/idempotency.md)
18. [Webhooks: receiving and sending](guide/webhooks.md)
19. [Job queues](guide/queue.md)
20. [Routes that also run on a schedule](guide/scheduled-routes.md)
21. [Endpoints that run the SQL they are sent](guide/sql-over-http.md)
22. [Routes as tools for AI assistants (MCP)](guide/mcp-tools.md)
23. [Running programs from a route](guide/run-programs.md)
24. [Calling other services](curl_httpfs.md)
25. [Data from Postgres](guide/postgres.md)
26. [Data from SQLite, MySQL and Parquet files](guide/sqlite-mysql-parquet.md)
27. [Recipes with other DuckDB extensions](guide/extension-composition.md)
23. [Calling other services, and streaming an LLM's answer](guide/call-other-services.md)
24. [Data from Postgres](guide/postgres.md)
25. [Data from SQLite, MySQL and Parquet files](guide/sqlite-mysql-parquet.md)
26. [Recipes with other DuckDB extensions](guide/extension-composition.md)
20. [Self-dispatch: SQL that runs SQL](guide/self-dispatch.md)
21. [Routes that also run on a schedule](guide/scheduled-routes.md)
22. [Endpoints that run the SQL they are sent](guide/sql-over-http.md)
23. [Routes as tools for AI assistants (MCP)](guide/mcp-tools.md)
24. [Calling other services](curl_httpfs.md)
25. [Data from Postgres](guide/postgres.md)
26. [Data from SQLite, MySQL and Parquet files](guide/sqlite-mysql-parquet.md)
27. [Recipes with other DuckDB extensions](guide/extension-composition.md)

**Run it**

27. [Install](guide/install.md)
28. [Running a server](guide/running-a-server.md)
29. [Reload when the file changes](guide/reload.md)
30. [Operating a running server](guide/operating.md)
31. [The admin page](guide/admin-page.md)
32. [SQL when a server starts and stops](guide/hooks.md)
33. [Monitoring: slow requests, metrics and traces](guide/monitoring.md)
34. [Docker](guide/docker.md)
35. [HTTPS](guide/https.md)
36. [Keeping your API after a restart](guide/after-a-restart.md)
37. [Catching breaking changes before you ship them](guide/catch-breaking-changes.md)
38. [Cached answers](guide/cache.md)
39. [Running the server fast](guide/performance.md)
40. [Limits on time, size and memory](RESOURCE_LIMITS.md)
41. [Compression](guide/compression.md)
42. [Static files](guide/static-files.md)
43. [Logging the SQL that runs](../QUERY_LOGGING.md)
28. [Install](guide/install.md)
29. [Running a server](guide/running-a-server.md)
30. [Operating a running server](guide/operating.md)
31. [The admin page](guide/admin-page.md)
32. [SQL when a server starts and stops](guide/hooks.md)
33. [Monitoring: slow requests, metrics and traces](guide/monitoring.md)
34. [Docker](guide/docker.md)
35. [HTTPS](guide/https.md)
36. [Keeping your API after a restart](guide/after-a-restart.md)
37. [Catching breaking changes before you ship them](guide/catch-breaking-changes.md)
38. [Cached answers](guide/cache.md)
39. [Running the server fast](guide/performance.md)
40. [Limits on time, size and memory](RESOURCE_LIMITS.md)
41. [Compression](guide/compression.md)
42. [Static files](guide/static-files.md)
43. [Logging the SQL that runs](../QUERY_LOGGING.md)
28. [Install](guide/install.md)
29. [Running a server](guide/running-a-server.md)
30. [Operating a running server](guide/operating.md)
31. [The admin page](guide/admin-page.md)
32. [SQL when a server starts and stops](guide/hooks.md)
33. [Monitoring: slow requests, metrics and traces](guide/monitoring.md)
34. [Docker](guide/docker.md)
35. [HTTPS](guide/https.md)
36. [Keeping your API after a restart](guide/after-a-restart.md)
37. [Catching breaking changes before you ship them](guide/catch-breaking-changes.md)
38. [Cached answers](guide/cache.md)
39. [Running the server fast](guide/performance.md)
40. [Limits on time, size and memory](RESOURCE_LIMITS.md)
41. [Compression](guide/compression.md)
42. [Static files](guide/static-files.md)
43. [Logging the SQL that runs](../QUERY_LOGGING.md)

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
