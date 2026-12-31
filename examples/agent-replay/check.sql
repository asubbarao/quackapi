-- Which past calls of AI agents would get another answer after change.sql? See README.md in this folder.
--
--   cd examples/agent-replay && duckdb -f check.sql

LOAD quackapi;
.mode trash

.read app.sql

SET VARIABLE transcripts = 'transcripts/*.jsonl';
SET VARIABLE mcp_server = 'orders';
.read before.sql

.read change.sql
.read after.sql

.mode box
SELECT tool, arguments, times_asked, outcome, detail
FROM agent_replay
ORDER BY outcome, times_asked DESC, tool, arguments;
