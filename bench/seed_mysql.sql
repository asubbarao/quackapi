-- Copies the tables the MySQL routes use. Load the mysql extension first; MYSQL_DSN names the database.
-- customers goes without its nested columns, and accounts and vectors stay out: MySQL has no date past 9999, HUGEINT, UUID or list type.
-- Usage: duckdb bench.duckdb -cmd "LOAD mysql_scanner" -cmd "ATTACH '$MYSQL_DSN' AS my (TYPE mysql)" -f seed_mysql.sql

CALL mysql_execute('my', 'CREATE TABLE world (id INT PRIMARY KEY, randomnumber INT NOT NULL)');
CALL mysql_execute('my', 'CREATE TABLE orders (id INT PRIMARY KEY, region VARCHAR(10), customer VARCHAR(20), amount DOUBLE, quantity INT, note VARCHAR(100))');
CALL mysql_execute('my', 'CREATE TABLE customers (id INT PRIMARY KEY, name VARCHAR(20) UNIQUE, tier VARCHAR(10))');
CALL mysql_execute('my', 'CREATE TABLE texts (id INT PRIMARY KEY, kind VARCHAR(20), body MEDIUMTEXT, characters INT, bytes INT)');
CALL mysql_clear_cache();
INSERT INTO my.world FROM world;
INSERT INTO my.orders FROM orders;
INSERT INTO my.customers SELECT id, name, tier::VARCHAR FROM customers;
INSERT INTO my.texts FROM texts;
CREATE TABLE my.wide AS FROM wide;
CALL mysql_execute('my', 'ALTER TABLE wide ADD PRIMARY KEY (id)');
CALL mysql_execute('my', 'ANALYZE TABLE world, orders, customers, texts, wide');
