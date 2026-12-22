CREATE ROUTE sh_echo GET '/sh/echo' AS SELECT * FROM read_csv('echo 1 |', header := false, columns := {'n': 'INTEGER'});
CREATE ROUTE sh_python GET '/sh/python' AS
SELECT * FROM read_csv('python3 -c "print(sum(range(1000)))" |', header := false, columns := {'n': 'INTEGER'});
CREATE ROUTE sh_sleep GET '/sh/sleep' AS SELECT * FROM read_csv('sleep 5; echo 1 |', header := false, columns := {'n': 'INTEGER'});
-- Deliberately unsafe: a request value is pasted into the command line.
CREATE ROUTE sh_unsafe GET '/sh/unsafe/:name' AS
SELECT * FROM read_csv('echo hello ' || $name || ' |', header := false, columns := {'line': 'VARCHAR'});
