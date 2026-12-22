"""Stand-in for "anything Python": take a base64 ticket title, print one JSON line."""
import base64
import json
import sys

title = base64.b64decode(sys.argv[1]).decode().lower()
is_bug = any(word in title for word in ("crash", "error", "fail", "broken"))
label = "bug" if is_bug else "question" if "?" in title else "task"
print(json.dumps({"label": label, "words": len(title.split())}))
