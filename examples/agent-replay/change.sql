-- The change to try. Each of these looks harmless from the SQL.

-- `total` is now a whole number of cents.
CREATE OR REPLACE ROUTE order_get GET '/orders/:id' ENVELOPE object EMPTY STATUS 404
  MCP TOOL 'Look up one order by its number'
  PARAM id INTEGER GE 1
AS SELECT id, customer, (total * 100)::BIGINT AS total, state FROM orders WHERE id = $id;

-- `n` is now called `max_rows`, like in the other tools. The address changed too.
CREATE OR REPLACE ROUTE order_list GET '/orders/list'
  MCP TOOL 'List orders in one state (open, sent or late), newest first'
  PARAM state VARCHAR
  PARAM max_rows INTEGER DEFAULT 3 GE 1 LE 50
AS SELECT id, customer, total FROM orders WHERE state = $state ORDER BY id DESC LIMIT $max_rows;
