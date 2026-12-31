-- Turns transcripts of AI agents into rows, and asks the routes of this database the same things again.
-- before.sql and after.sql in this folder use it.

-- One row for each call of a tool of the MCP server `server`, from Claude Code transcripts. A resumed session copies
-- its earlier lines into a new file, so a call is told apart by its id.
CREATE OR REPLACE MACRO agent_calls_from(transcript_files, server) AS TABLE
WITH transcript_lines AS (
    SELECT timestamp AS said_at, message.content AS content
    FROM read_ndjson(transcript_files, ignore_errors := true, maximum_object_size := 67108864,
                     columns := {timestamp: 'TIMESTAMPTZ', message: 'STRUCT(content JSON)'})
), message_blocks AS (
    SELECT said_at, unnest(from_json(CASE json_type(content) WHEN 'ARRAY' THEN content END,
        '[{"type":"VARCHAR","id":"VARCHAR","name":"VARCHAR","input":"JSON","tool_use_id":"VARCHAR","content":"JSON","is_error":"BOOLEAN"}]'
    ), recursive := true)
    FROM transcript_lines
), tool_calls AS (
    SELECT id AS call_id, min(said_at) AS called_at, first(name[length(concat('mcp__', server, '__')) + 1:]) AS tool,
           first(input) AS arguments
    FROM message_blocks
    WHERE type = 'tool_use' AND starts_with(name, concat('mcp__', server, '__'))
    GROUP BY id
), tool_results AS (
    SELECT tool_use_id AS call_id, coalesce(bool_or(is_error), false) AS agent_got_error,
           first(CASE json_type(content) WHEN 'ARRAY' THEN array_to_string(content ->> '$[*].text', chr(10))
                                         ELSE content ->> '$' END) AS agent_got
    FROM message_blocks
    WHERE type = 'tool_result'
    GROUP BY tool_use_id
)
FROM tool_calls LEFT JOIN tool_results USING (call_id);

CREATE OR REPLACE MACRO sql_text(value) AS concat('''', replace(value, '''', ''''''), '''');

-- Sends every different call in the table `calls` to /mcp, as the agent did, and returns what the agent would get now.
-- Only tools marked read-only are called. Middleware, sign-in and checks of the arguments apply as they do for an agent.
-- `headers` are those of the agent's connection, such as an API key.
CREATE OR REPLACE MACRO ask_agent_calls(calls, headers) AS TABLE
WITH questions AS (
    SELECT md5(concat_ws(chr(10), tool, arguments)) AS question_id, tool, arguments, count(call_id) AS times_asked,
           max(called_at) AS last_asked
    FROM query_table(calls)
    GROUP BY tool, arguments
), tools AS (
    SELECT unnest(from_json(decode(body),
        '{"result":{"tools":[{"name":"VARCHAR","annotations":{"readOnlyHint":"BOOLEAN"}}]}}').result.tools, recursive := true)
    FROM quackapi_request('POST', '/mcp', '{"jsonrpc":"2.0","id":1,"method":"tools/list"}',
                          headers := MAP {'Content-Type': 'application/json'})
), requests AS (
    SELECT q.*, CASE WHEN t.name IS NULL THEN 'there is no such tool'
                     WHEN NOT t.readOnlyHint THEN 'it is not marked read-only' END AS not_sent,
           concat('SELECT decode(body) AS answer FROM quackapi_request(''POST'', ''/mcp'', ',
                  sql_text(json_object('jsonrpc', '2.0', 'id', 1, 'method', 'tools/call',
                                       'params', json_object('name', q.tool, 'arguments', q.arguments))::VARCHAR),
                  ', headers := MAP {',
                  array_to_string(list_transform(
                      map_entries(map_concat(headers, MAP {'Content-Type': 'application/json', 'X-Request-ID': question_id})),
                      lambda header: concat(sql_text(header.key), ': ', sql_text(header.value))), ', '),
                  '})') AS request
    FROM questions q LEFT JOIN tools t ON t.name = q.tool
), receipts AS (
    SELECT * EXCLUDE request, CASE WHEN not_sent IS NULL THEN quackapi_selfdispatch(request) END AS receipt
    FROM requests
), replies AS (
    SELECT * EXCLUDE receipt,
           CASE WHEN receipt.status <> 200 THEN error(concat('Could not call ', tool, ': ', receipt.error)) ELSE
               from_json(from_json(receipt.body, '[{"answer":"VARCHAR"}]')[1].answer,
                         '{"result":{"content":[{"text":"VARCHAR"}],"isError":"BOOLEAN"},"error":{"message":"VARCHAR"}}')
           END AS reply
    FROM receipts
)
SELECT * EXCLUDE reply, coalesce(reply.result.content[1].text, reply.error.message) AS answer,
       coalesce(reply.result.isError, reply.error IS NOT NULL) AS refused
FROM replies;
