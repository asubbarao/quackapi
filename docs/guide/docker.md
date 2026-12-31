# Docker

The image runs one SQL file as a server. Put your tables and routes in `app.sql`:

```sql
CREATE TABLE IF NOT EXISTS visits (page VARCHAR);

CREATE ROUTE visit POST '/visits/:page' STATUS 201 ENVELOPE object AS
INSERT INTO visits SELECT $page RETURNING *;

CREATE ROUTE count_visits GET '/visits' AS
SELECT page, count(*) AS visits FROM visits GROUP BY page ORDER BY page;
```

Build the image once. There is no published image yet, and the build compiles DuckDB, so the first one is slow:

```sh
docker build -t quackapi https://github.com/asubbarao/quackapi.git
```

Then start the server from the folder that holds `app.sql`:

```sh
docker run -p 127.0.0.1:8000:8000 -v ./app.sql:/app/app.sql:ro -v visits:/data quackapi
```

```sh
curl -X POST http://127.0.0.1:8000/visits/home
# {"page":"home"}

curl http://127.0.0.1:8000/visits
# [{"page":"home","visits":1}]
```

`-p 127.0.0.1:8000:8000` lets only your own machine reach the server. Before you change it to `-p 8000:8000`, which
lets others in, read [Security](../../README.md#security).

The [orders example](../../examples/orders/README.md) runs the same way: mount `./examples/orders/app.sql` instead,
and change its `demo-key` before anyone else can reach it.

## The database

Tables are kept in `/data/app.duckdb`. `-v visits:/data` above keeps `/data` in a Docker volume named `visits`, so the
next container has them too. Your `app.sql` runs at every start, so write `CREATE TABLE IF NOT EXISTS`.

To use a folder of your own, let the container write to it as you:

```sh
docker run -p 127.0.0.1:8000:8000 -v ./app.sql:/app/app.sql:ro -v ./data:/data --user "$(id -u):$(id -g)" quackapi
```

Create `data` first; if Docker creates it, it belongs to root and the server cannot write there. Mount the folder,
not only the database file, because DuckDB keeps a second file next to it. Only one container at a time can open a
database.

To open a database with another name, give the whole command after the image name:

```sh
docker run … quackapi /data/orders.duckdb -f /app/app.sql -f /usr/share/quackapi/serve.sql
```

## Secrets

Keep them out of `app.sql` and hand them to the container as environment variables:

```sql
CREATE AUTH staff AS JWT (SECRET getenv('JWT_SECRET'));
```

```sh
docker run -p 127.0.0.1:8000:8000 -v ./app.sql:/app/app.sql:ro -v visits:/data --env-file secrets.env quackapi
```

`secrets.env` has one `NAME=value` per line. When a variable is missing, the container stops with an error that names
it. [More about this](auth.md#keep-the-secret-out-of-your-sql).

## Your own server options

If `app.sql` does not start a server, the container starts one on port 8000. To choose the
[options](running-a-server.md) yourself, end `app.sql` with:

```sql
FROM quackapi_serve(8000, host := '0.0.0.0', block := true, cors_origins := 'https://example.com');
```

Both `host` and `block` are needed: without the first nothing outside the container can reach the server, and without
the second the container stops at once with an error. Keep port 8000, which the health check uses, and choose the
outside port with `-p`.

To have the container follow `app.sql` when you save it, add `reload := '/app/app.sql'` to that line and mount the
folder, `-v .:/app:ro`, not the file alone ([why](reload.md#good-to-know)).

## Stopping, health and logs

- `docker stop` lets the server close and exits with status 0.
- `docker ps` shows `healthy` once the server answers on its network address.
- An error in `app.sql` stops the container with status 1. The error and the log of requests are in `docker logs`.

## What is in the image

- DuckDB 2.0 with quackapi built in, on a base with no shell or package manager. It runs as user 65532, not root.
- The [memory allocator setting](performance.md) that makes every route faster is on.
- The JSON, Parquet and time zone extensions. DuckDB downloads others when they are first used, which needs internet
  access. Install one while building your own image to avoid that:

  ```dockerfile
  FROM quackapi
  RUN ["duckdb", "-c", "INSTALL postgres"]
  COPY app.sql /app/app.sql
  ```

  With `--user`, add `-e HOME=/data` so that DuckDB has a folder to download them to. It does not see the ones in
  your own image then.

- Calls to other services use DuckDB's own client. For the [faster one](../curl_httpfs.md), start the server
  yourself as above with `http_client := 'curl'`.

For a DuckDB shell in the container, run `docker run -it quackapi :memory:`.
