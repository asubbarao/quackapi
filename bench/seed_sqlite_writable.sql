-- seed_writable.sql for a SQLite file. Each server gets a fresh file at every start. Write-ahead logging is on, as SQLite advises for a web server.
FROM sqlite_query('lite', 'CREATE TABLE stock (id INTEGER PRIMARY KEY, quantity INTEGER)');
FROM sqlite_query('lite', 'CREATE TABLE stock_moves (stock_id INTEGER, change INTEGER)');
INSERT INTO lite.stock SELECT range, hash(range, 'stock') % 1000 FROM range(1, 2000001);
