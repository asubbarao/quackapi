# Row access & masking policies

Policies are a security leapfrog over vanilla FastAPI: **claims-keyed row filters** and **column masks** expressed in SQL, bound to tables, enforced on HTTP handlers that touch those tables.

All examples run against `build/release/duckdb -unsigned` with `LOAD quackapi;`.

---

## The idea

1. Authenticate with JWT (or API key).  
2. Claims bind as `$claims_tenant`, `$claims_role`, `$claims_sub`, …  
3. A **row access policy** is a boolean expression over table columns + claims.  
4. A **masking policy** rewrites a column value (placeholder `val` = original).  
5. `ALTER TABLE` binds policies to tables/columns.  
6. Routes that `SELECT` from bound tables get filters/masks automatically.

Unauthenticated access to a policied table fails **closed** (HTTP **403**).

A policy can use its own columns and `$claims_*`. Any other parameter is refused when you create it, because a request
could set it. `ALTER TABLE` refuses a table or a column that does not exist, and a column of another type than the policy's.

---

## Row access policy

```sql
CREATE TABLE pol_orders (
  id INTEGER,
  tenant_id VARCHAR,
  amount INTEGER
);

INSERT INTO pol_orders VALUES
  (1, 'acme', 100),
  (2, 'beta', 200),
  (3, 'acme', 150);

CREATE AUTH jwt_pol AS JWT ( SECRET 'policy-http-secret' );

CREATE ROW ACCESS POLICY tenant_isolation
  AS (tenant_id VARCHAR) RETURNS BOOLEAN
  USING (tenant_id = $claims_tenant OR $claims_role = 'admin');

ALTER TABLE pol_orders
  ADD ROW ACCESS POLICY tenant_isolation ON (tenant_id);

CREATE ROUTE list_orders GET '/orders' REQUIRE jwt_pol AS
SELECT id, tenant_id, amount FROM pol_orders ORDER BY id;
```

JWT payload for tenant `acme`, role `user` → only acme rows:

```sh
curl http://127.0.0.1:8000/orders -H "Authorization: Bearer $JWT_ACME"
# [{"id":1,"tenant_id":"acme","amount":100},{"id":3,"tenant_id":"acme","amount":150}]
# HTTP 200
```

Admin role (`$claims_role = 'admin'`) sees all tenants.  
Missing JWT on a `REQUIRE` route → **401** (auth runs before policy).  
Public route on a policied table without claims → **403** “Policy denies…”.

---

## Masking policy

```sql
CREATE TABLE pol_users (
  id INTEGER,
  email VARCHAR,
  tenant_id VARCHAR
);

CREATE MASKING POLICY mask_email ON VARCHAR
  USING (CASE WHEN $claims_role = 'admin' THEN val ELSE '***' END);

ALTER TABLE pol_users
  ADD ROW ACCESS POLICY tenant_isolation ON (tenant_id);

ALTER TABLE pol_users
  MODIFY COLUMN email SET MASKING POLICY mask_email;

CREATE ROUTE list_users GET '/users' REQUIRE jwt_pol AS
SELECT id, email, tenant_id FROM pol_users ORDER BY id;
```

| Role | `email` column |
|------|----------------|
| `user` | `***` |
| `admin` | real address |

`val` is the original column value inside the masking expression.

---

## What a route may do once a policy exists

quackapi reads the SQL of every route, stream and middleware before it runs. Tables without a policy are not affected, except through the forms in the last row.

| The SQL | What happens |
|---------|--------------|
| Reads and writes only tables without a policy | Runs unchanged |
| Reads a protected table, also inside an `INSERT`, `UPDATE`, `DELETE`, `MERGE` or `COPY (SELECT …) TO` | The filter and masks apply. Without a login: **403** |
| Writes to a protected table | **403**. Routes made by [`CREATE API FOR TABLE … WRITABLE`](table-api.md#policies) can: they apply the policies to the write |
| Writes to a table whose trigger reads or writes a protected table | **403** |
| Uses something quackapi cannot look inside: a view, a macro, most table functions, `CREATE`, `ALTER`, `DROP`, or SQL from the request (`AS $sql`) | **403**, even when no protected table is involved |

The query of a [`BASIC`](auth.md) sign-in and the `ALLOW` of a login run before there is a caller, so policies do not apply to them.

A view that lives in an attached Postgres, MySQL or SQLite database is the exception: DuckDB shows it as a table of its own, so a policy on the table it reads does not reach it. Add the policy to such a view as well, or keep it out of routes.

The statement that binds a policy names the routes that it stops, and [`quackapi_check()`](catch-breaking-changes.md) says why. A client that is signed in reads "This endpoint is not allowed to read or write protected data".

These table functions are allowed, because they cannot reach a protected table:

| Function | Condition |
|----------|-----------|
| `unnest`, `range`, `generate_series`, `json_each`, `json_tree` | |
| `read_parquet`, `read_csv`, `read_json` and their variants | The file names are written in the route and end in `.parquet`, `.csv`, `.tsv` or `.json` (also `.gz` and `.zst`). `FROM 'plays/*.parquet'` works as well |
| `postgres_query`, `mysql_query` | The database and the SQL are written in the route, and no policy is on a table outside DuckDB. An attached table, `FROM pg.orders`, works too |
| [`quackapi_load`](reload.md#deploy-without-a-restart) | The file names are written in the route |
| quackapi's own lists, such as `quackapi_api_keys()`, `quackapi_requests()` and `quackapi_metrics()` | Not `quackapi_queues()`, `quackapi_recorded()` and `quackapi_spans()` |

`read_text`, `read_blob` and `FROM 'other.db'` are refused, because they can read a database file. A file that you exported from a protected table has no policy. `quackapi_selfdispatch` answers 403 in its receipt.

```sql
-- orders has a policy, order_log does not
CREATE ROUTE log_view POST '/log' REQUIRE jwt_pol AS
INSERT INTO order_log SELECT id, now() FROM pol_orders RETURNING id;
-- inserts only the orders this caller may see
```

A write to a protected table is refused because the policy says which rows a caller may see. It does not say which rows they may change.

### What constraints give away

A constraint holds over all rows, hidden or not. So a caller who may write to a table can learn one fact at a time from what is refused:

- A primary key or `UNIQUE` column says that a value is taken, also by a hidden row.
- A foreign key says whether a row exists in the table it refers to, and whether other rows refer to the one being deleted.
- A `CHECK` that compares a column with a masked one can be tried until the masked value is known.

A masking policy that answers `NULL` lets a caller fill in a value that really is `NULL`, because the two look the same.

Where that matters, use random keys such as `uuid()`, and let callers write through a route that decides what to say. PostgreSQL's row security [has the same limit](https://www.postgresql.org/docs/current/ddl-rowsecurity.html).

Every 403 from a policy writes the reason and the SQL to the server's error output. The client gets only the 403.

A policy belongs to the table under every name it has: `orders`, `main.orders` and `mydb.orders` are the same table. A policy goes by name, so a table that has one, a column that it reads or masks, and an attached database around them cannot be renamed until you take the policy off:

```sql
ALTER TABLE pol_orders DROP ROW ACCESS POLICY tenant_isolation;
ALTER TABLE pol_orders RENAME TO pol_sales;
ALTER TABLE pol_sales ADD ROW ACCESS POLICY tenant_isolation ON (tenant_id);
```

Do this while no server is running, because the rows are open to every route between the first line and the last. A transaction does not hide them: a policy statement holds for every request at once, and `ROLLBACK` takes it back. `DROP ROW ACCESS POLICY <name>` without a table removes the policy from every table that has it.

With [one database per tenant](auth.md#one-database-per-tenant), a policy on one tenant's table protects the table of that name in every tenant's database.

---

## Inspect

```sql
SELECT name, kind, signature, expression, bound_table, bound_columns
FROM quackapi_policies();
```

| kind | Meaning |
|------|---------|
| `ROW_ACCESS` | Row filter |
| `MASKING` | Column rewrite |

---

## Grammar

```sql
CREATE [OR REPLACE] ROW ACCESS POLICY <name>
  AS (<col> [<type>] [, ...]) RETURNS BOOLEAN
  USING (<boolean expr>);

CREATE [OR REPLACE] MASKING POLICY <name>
  ON <type>
  USING (<expr using val and $claims_*>);

ALTER TABLE <t> ADD [OR REPLACE] ROW ACCESS POLICY <name> ON (<cols>);
ALTER TABLE <t> DROP ROW ACCESS POLICY <name>;
ALTER TABLE <t> MODIFY COLUMN <col> SET MASKING POLICY <name>;
ALTER TABLE <t> MODIFY COLUMN <col> UNSET MASKING POLICY;

DROP ROW ACCESS POLICY <name>;
DROP MASKING POLICY <name>;
```

Names must be unique across both policy kinds.

---

## Design notes

- Policies are **helpers**, not a full multi-tenant RBAC product.
- Prefer JWT claims you control (`tenant`, `role`) over trusting query params.  
- Combine with [CREATE GROUP](groups.md) so every `/api/v1/*` route requires the same auth scheme.

---

## Next

- [Static files](static-files.md)  
- [OpenAPI](openapi.md)
