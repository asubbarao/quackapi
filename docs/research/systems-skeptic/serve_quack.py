import duckdb, sys, os, re
db = sys.argv[1]; port = int(sys.argv[2]) if len(sys.argv) > 2 else 8000
opts = sys.argv[3] if len(sys.argv) > 3 else "access_log := false"
routes = sys.argv[4] if len(sys.argv) > 4 else "routes.sql"
c = duckdb.connect(db, config={'allow_unsigned_extensions': 'true'})
c.execute("LOAD 'quackapi.duckdb_extension'")
for stmt in open(routes).read().split(';\n'):
    if stmt.strip():
        c.execute(stmt)
print(c.execute(f"SELECT * FROM quackapi_serve({port}, {opts}, block := true)").fetchall())
