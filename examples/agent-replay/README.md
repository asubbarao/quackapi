# Replay what AI agents asked

AI assistants call your routes as [tools](../../docs/guide/mcp-tools.md), and their transcripts keep every call. Before
you change a route, this example asks the same things again and shows which past calls would now get another answer.

```sh
cd examples/agent-replay
duckdb -f check.sql
```

[`app.sql`](app.sql) is a small orders API with four tools, [`transcripts/`](transcripts/) holds a made-up session that
used them, and [`change.sql`](change.sql) is the change to try. It prints:

```
order_list   | {"state":"late","n":2}               | 1 | broken  | Unknown argument "n". This tool takes: state, max_rows
order_get    | {"id":12}                            | 2 | changed | $.total is 1500, was 15.00
order_get    | {"id":40}                            | 1 | changed | $.total is 5000, was 50.00
order_get    | {"id":0}                             | 1 | same    | NULL
order_get    | {"id":9999}                          | 1 | same    | NULL
order_list   | {"state":"open"}                     | 1 | same    | NULL
order_totals | {}                                   | 1 | same    | NULL
order_find   | {"customer":"customer-5"}            | 1 | skipped | there is no such tool
order_note   | {"id":12,"note":"called, it's fine"} | 1 | skipped | it is not marked read-only
```

The columns are the tool, its arguments, how often agents asked exactly that, the outcome and the reason. The new
address of `order_list` breaks nothing, because agents only know the tool.

## Use it on your own app

Copy `calls.sql`, `before.sql` and `after.sql` next to your app. Then, in one DuckDB session on
[a copy of your database](../../docs/guide/catch-breaking-changes.md#the-data-has-to-match):

```sql
LOAD quackapi;
.read app.sql                                                     -- your tables and routes, without quackapi_serve

SET VARIABLE transcripts = '~/.claude/projects/**/*.jsonl';       -- Claude Code keeps them here
SET VARIABLE mcp_server = 'orders';                               -- the server's name in `claude mcp add`
SET VARIABLE agent_headers = MAP {'X-API-Key': 'k-acme'};         -- only if the tools need a sign-in
.read before.sql

.read change.sql                                                  -- CREATE OR REPLACE ROUTE …
.read after.sql
FROM agent_replay;
```

| Outcome | Meaning |
|---------|---------|
| `broken` | The tool is gone, or it now refuses what the agent sent. `detail` is the message the agent would get |
| `changed`, `reordered`, `unstable`, `same` | As in [`quackapi_replay()`](../../docs/guide/catch-breaking-changes.md#replay-them-against-new-code) |
| `skipped` | Not asked, for the reason in `detail` |

`agent_replay` also has both answers, `answer_before` and `answer_after`. For CI, fail on `outcome IN ('broken', 'changed')`.

`agent_calls` has every call with what the agent got at the time, so it also shows which tools agents struggle with:

```sql
SELECT tool, count(call_id) AS calls, count(call_id) FILTER (agent_got_error) AS errors
FROM agent_calls GROUP BY tool ORDER BY errors DESC;
```

## How it works

1. `before.sql` reads the calls from the transcripts and sends each different one to `/mcp` in process, as an agent
   would. So the comparison is with today's answer, not with the agent's: rows that changed since then don't count.
2. `quackapi_record()` keeps the requests these calls turn into.
3. `after.sql` asks again. If the text is not the same, `quackapi_replay()` compares the new answer with the old one.

## Good to know

- **Use a copy of the database.** Only tools marked read-only are called, which means a `GET` whose SQL reads. A `SELECT`
  that calls a function with side effects, such as `nextval`, counts as reading and does run.
- **Transcripts hold personal data**, and so do the tables made from them. Keep both out of git.
- It starts a new recording, so don't run it in a server that is recording requests.
- It does not work in a database with row policies, because it uses `quackapi_selfdispatch`. It stops with an error.
- It reads transcripts of Claude Code. For another agent, fill `agent_calls` yourself, with the columns `call_id`,
  `called_at`, `tool` and `arguments` (JSON), and leave out the line in `before.sql` that makes it.
