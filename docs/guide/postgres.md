# Routes over PostgreSQL

```sql
INSTALL postgres;
LOAD postgres;
ATTACH 'host=127.0.0.1 dbname=mydb' AS pg (TYPE postgres);
CREATE ROUTE orders GET '/orders/:id' AS
  SELECT * FROM pg.public.orders WHERE id = $id::BIGINT;
```

Configure credentials using DuckDB secrets or PostgreSQL environment variables.
The former quackapi `pg_dsn` option and `quackapi_pg_dsn` setting are retired:
nonempty values now fail explicitly. Attach the database with the PostgreSQL
extension and use the attached catalog in route SQL. PostgreSQL-specific SQL can
also use the extension's `postgres_query` and `postgres_execute` functions.
