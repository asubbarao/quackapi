"""Runs examples/agent-replay as its README says, and its scripts on tools that change in every way they can.

Usage: test_example_agent_replay.py <duckdb binary> [<quackapi extension>]
"""

import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import test_examples
from test_examples import REPO, local, use_binaries

BEFORE = """
CREATE TABLE numbers AS SELECT i FROM range(4) r(i);
CREATE TABLE written (i INTEGER);
CREATE AUTH keys AS API_KEY;
FROM quackapi_add_api_key('keys', 'k-acme', 'acme');
CREATE ROUTE private GET '/private' REQUIRE keys MCP TOOL 'x' AS SELECT $claims_sub AS me, 1 AS v;
CREATE ROUTE clock GET '/clock' MCP TOOL 'x' AS SELECT random() AS r;
CREATE ROUTE sorted GET '/sorted' MCP TOOL 'x' AS SELECT i FROM numbers ORDER BY i;
CREATE ROUTE gone GET '/gone' MCP TOOL 'x' AS SELECT 1 AS a;
CREATE ROUTE writes GET '/writes' MCP TOOL 'x' AS SELECT 1 AS a;
CREATE ROUTE moved GET '/moved' MCP TOOL 'x' AS SELECT 1 AS a;
CREATE ROUTE fails GET '/fails' MCP TOOL 'x' AS SELECT 1 AS a;
CREATE ROUTE fixed GET '/fixed' MCP TOOL 'x' AS SELECT error('no') AS a;
CREATE ROUTE echo GET '/echo/:a' MCP TOOL 'x' PARAM a VARCHAR AS SELECT $a AS a;
CREATE ROUTE large GET '/large' MCP TOOL 'x' AS SELECT repeat('x', 200000) AS a;
CREATE ROUTE posts POST '/posts' MCP TOOL 'x' AS INSERT INTO written VALUES (1) RETURNING i;
"""
CHANGE = """
CREATE OR REPLACE ROUTE private GET '/private' REQUIRE keys MCP TOOL 'x' AS SELECT $claims_sub AS me, 2 AS v;
CREATE OR REPLACE ROUTE sorted GET '/sorted' MCP TOOL 'x' AS SELECT i FROM numbers ORDER BY i DESC;
CREATE OR REPLACE ROUTE gone GET '/gone' AS SELECT 1 AS a;
CREATE OR REPLACE ROUTE writes POST '/writes' MCP TOOL 'x' AS INSERT INTO written VALUES (1) RETURNING i;
CREATE OR REPLACE ROUTE moved GET '/new' MCP TOOL 'x' AS SELECT 1 AS a;
CREATE OR REPLACE ROUTE fails GET '/fails' MCP TOOL 'x' AS SELECT error('boom') AS a;
CREATE OR REPLACE ROUTE fixed GET '/fixed' MCP TOOL 'x' AS SELECT 1 AS a;
CREATE OR REPLACE ROUTE large GET '/large' MCP TOOL 'x' AS SELECT repeat('y', 200000) AS a;
"""
OUTCOMES = {
    "private": "changed",
    "clock": "unstable",
    "sorted": "reordered",
    "gone": "broken",
    "writes": "skipped",
    "moved": "same",
    "fails": "broken",
    "fixed": "changed",
    "echo": "same",
    "large": "changed",
    "posts": "skipped",
}
SETTINGS = """
SET VARIABLE transcripts = 'sessions/*.jsonl';
SET VARIABLE mcp_server = 'app';
SET VARIABLE agent_headers = MAP {'X-API-Key': 'k-acme'};
"""


def duckdb(folder, script):
    return subprocess.run([*test_examples.SHELL, "-f", script], cwd=folder, capture_output=True, text=True, timeout=60)


def rows(folder, script):
    ran = duckdb(folder, script)
    assert ran.returncode == 0, ran.stderr
    return json.loads(ran.stdout)


def transcript():
    """Two copies of a session, as after resuming it, ending in a line that is still being written."""
    lines = [{"type": "user", "timestamp": "2026-12-30T10:00:00Z", "message": {"role": "user", "content": "hi"}}]
    for number, tool in enumerate(OUTCOMES):
        arguments = {"a": "it's {{ 100% }} $1 é?&"} if tool == "echo" else {}
        call = {"type": "tool_use", "id": f"call{number}", "name": f"mcp__app__{tool}", "input": arguments}
        text = "plain" if number % 2 else [{"type": "text", "text": "in"}, {"type": "text", "text": "parts"}]
        result = {"type": "tool_result", "tool_use_id": f"call{number}", "content": text, "is_error": tool == "fixed"}
        for role, block in (("assistant", call), ("user", result)):
            lines.append({"type": role, "timestamp": "2026-12-30T10:00:01Z", "message": {"content": [block]}})
    lines.append(
        {
            "type": "assistant",
            "timestamp": "2026-12-30T10:00:02Z",
            "message": {"content": [{"type": "tool_use", "id": "other", "name": "mcp__apple__gone", "input": {}}]},
        }
    )
    return "\n".join(map(json.dumps, lines * 2)) + '\n{"type":"assis'


def example(folder):
    """The table in the README is what check.sql prints."""
    check = folder / "check.sql"
    check.write_text(check.read_text().replace(".mode box", ".mode json"))
    page = (folder / "README.md").read_text()
    shown = [re.split(r" *\| +", line) for line in page.split("It prints:\n\n```\n")[1].split("\n```")[0].split("\n")]
    names = ("tool", "arguments", "times_asked", "outcome", "detail")
    got = []
    for row in rows(folder, "check.sql"):
        arguments = row["arguments"]
        row["arguments"] = arguments if isinstance(arguments, str) else json.dumps(arguments, separators=(",", ":"))
        got.append(["NULL" if row[name] is None else str(row[name]) for name in names])
    assert got == shown, f"got {got}\nthe README shows {shown}"


def every_change(folder):
    (folder / "sessions").mkdir()
    (folder / "sessions/one.jsonl").write_text(transcript())
    start = local("LOAD quackapi;\n") + ".mode trash\n"
    (folder / "every.sql").write_text(
        start
        + BEFORE
        + SETTINGS
        + ".read before.sql\n"
        + CHANGE
        + ".read after.sql\n.mode json\n"
        + "SELECT tool, outcome, detail, times_asked, c.agent_got, c.agent_got_error, (SELECT count(i) FROM written) AS written"
        " FROM agent_replay JOIN agent_calls c USING (tool);\n"
    )
    replay = {row["tool"]: row for row in rows(folder, "every.sql")}
    assert {tool: row["outcome"] for tool, row in replay.items()} == OUTCOMES, replay
    assert {row["times_asked"] for row in replay.values()} == {1}, "a resumed session counts a call twice"
    assert {row["written"] for row in replay.values()} == {0}, "a tool that writes was called"
    assert replay["private"]["detail"] == "$[0].v is 2, was 1", replay["private"]
    assert replay["fails"]["detail"].startswith("HTTP 500"), replay["fails"]
    assert replay["gone"]["detail"] == "there is no such tool", replay["gone"]
    assert replay["writes"]["detail"] == "it is not marked read-only", replay["writes"]
    assert {row["agent_got"] for row in replay.values()} == {"plain", "in\nparts"}, replay
    assert [tool for tool, row in replay.items() if row["agent_got_error"]] == ["fixed"], replay

    # Calls it cannot make must stop it, not pass as the same.
    policy = (
        "CREATE ROW ACCESS POLICY p AS (i BIGINT) RETURNS BOOLEAN USING (i > 0);\n"
        "ALTER TABLE numbers ADD ROW ACCESS POLICY p ON (i);\n"
    )
    (folder / "policy.sql").write_text(".bail on\n" + start + BEFORE + policy + SETTINGS + ".read before.sql\n")
    refused = duckdb(folder, "policy.sql")
    assert refused.returncode != 0 and "Could not call" in refused.stderr, refused


if __name__ == "__main__":
    use_binaries(sys.argv)
    with tempfile.TemporaryDirectory() as temporary:
        folder = Path(temporary) / "agent-replay"
        shutil.copytree(REPO / "examples/agent-replay", folder)
        check = folder / "check.sql"
        check.write_text(local(check.read_text()))
        example(folder)
        every_change(folder)
    print("agent-replay: the README and every kind of change hold")
