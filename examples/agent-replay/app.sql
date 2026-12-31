-- The example app: orders that an AI assistant can look up and add notes to. See README.md in this folder.
-- It only makes the tables and routes. Add `FROM quackapi_serve(8000, block := true);` to serve them.

CREATE TABLE orders AS
SELECT id::INTEGER AS id, concat('customer-', id % 7) AS customer, (id * 1.25)::DECIMAL(10, 2) AS total,
       ['open', 'sent', 'late'][id % 3 + 1] AS state
FROM range(1, 201) numbers(id);

CREATE TABLE notes (order_id INTEGER, note VARCHAR);

CREATE ROUTE order_get GET '/orders/:id' ENVELOPE object EMPTY STATUS 404
  MCP TOOL 'Look up one order by its number'
  PARAM id INTEGER GE 1
AS SELECT id, customer, total, state FROM orders WHERE id = $id;

CREATE ROUTE order_list GET '/orders'
  MCP TOOL 'List orders in one state (open, sent or late), newest first'
  PARAM state VARCHAR
  PARAM n INTEGER DEFAULT 3 GE 1 LE 50
AS SELECT id, customer, total FROM orders WHERE state = $state ORDER BY id DESC LIMIT $n;

CREATE ROUTE order_totals GET '/totals'
  MCP TOOL 'Number of orders and their value, for each state'
AS SELECT state, count(id) AS orders, sum(total) AS total FROM orders GROUP BY state ORDER BY state;

CREATE ROUTE order_note POST '/orders/:id/note' STATUS 201 ENVELOPE object
  MCP TOOL 'Add a note to an order'
  PARAM id INTEGER
  PARAM note VARCHAR
AS INSERT INTO notes VALUES ($id, $note) RETURNING order_id, note;
