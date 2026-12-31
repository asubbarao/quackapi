"""Runs every ```sql block of docs/guide/self-dispatch.md in order and checks what they leave behind.

Usage: test_self_dispatch_guide.py <duckdb binary> [<quackapi extension>]
"""

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

PAGE = Path(__file__).resolve().parents[2] / "docs/guide/self-dispatch.md"
PORT = "29720"

load = f"LOAD '{Path(sys.argv[2]).resolve()}';" if len(sys.argv) > 2 else "LOAD quackapi;"
blocks = re.findall(r"^```sql\n(.*?)^```", PAGE.read_text(), re.M | re.S)
guide = "\n".join(blocks).replace("8000", PORT)

CHECKS = f"""
SELECT sleep_ms(3000);
SELECT 'check' AS check, {{
  items: (SELECT count(*) FROM items),
  cheap: (SELECT list(price ORDER BY price) FROM cheap),
  plan: (SELECT list(DISTINCT status) FROM plan),
  stock_now: (SELECT list(in_stock ORDER BY id) FROM stock_now),
  shots: (SELECT list(price ORDER BY id) FROM shots),
  runs: (SELECT list(DISTINCT status) FROM quackapi_queue_runs('gun')),
  running: (SELECT sum(running) FROM quackapi_lanes())::INTEGER
}} AS found;
FROM quackapi_stop({PORT});
"""

with tempfile.TemporaryDirectory() as folder:
    ran = subprocess.run(
        [str(Path(sys.argv[1]).resolve()), "-unsigned", "-no-agent", "-jsonlines"],
        input=load + "\n" + guide + CHECKS,
        capture_output=True,
        text=True,
        cwd=folder,
        timeout=100,
    )
assert "Error" not in ran.stderr.replace("IO Error: Failed to download", ""), ran.stderr
rows = [json.loads(line) for line in ran.stdout.splitlines() if line.startswith("{")]

calls = [row for row in rows if "server" in row]
assert len(calls) == 12 and all(call["status"] == 200 for call in calls), calls
assert [row["twice"] for row in rows if "twice" in row] == [2, 4, 6, 8, 10, 12], rows
found = next(row["found"] for row in rows if row.get("check") == "check")
assert found == {
    "items": 6,
    "cheap": [10, 20, 30],
    "plan": [200],
    "stock_now": [1, 2, 0, 1, 2, 0],
    "shots": [10, 20, 30, 40, 50, 60],
    "runs": [200],
    "running": 0,
}, found
print(f"ok: {len(blocks)} examples of the guide")
