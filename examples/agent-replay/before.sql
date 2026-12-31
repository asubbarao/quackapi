-- Before the change: read what agents asked, and keep what the routes answer today. Set these first:
--
--   SET VARIABLE transcripts = '~/.claude/projects/**/*.jsonl';
--   SET VARIABLE mcp_server = 'orders';                                  -- its name in `claude mcp add`
--   SET VARIABLE agent_headers = MAP {'X-API-Key': 'k-acme'};            -- if the tools need a sign-in

.read calls.sql

CREATE OR REPLACE TABLE agent_calls AS FROM agent_calls_from(getvariable('transcripts'), getvariable('mcp_server'));

FROM quackapi_record();
CREATE OR REPLACE TABLE answers_before AS
FROM ask_agent_calls('agent_calls', coalesce(getvariable('agent_headers'), MAP {}::MAP(VARCHAR, VARCHAR)));
FROM quackapi_record_stop();
CREATE OR REPLACE TABLE recorded_before AS FROM quackapi_recorded();
