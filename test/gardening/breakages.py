"""Breaks quackapi on purpose, in about 16,000 places, to see which tests notice.

    python3 test/gardening/breakages.py build              after `make release GEN=ninja`; about 4 minutes on 4 cores
    python3 test/gardening/breakages.py at   auth:100-200  the breakages in those lines of src/quackapi_auth.cpp
    python3 test/gardening/breakages.py run  TEST [ID]     one test, with one breakage switched on
    python3 test/gardening/breakages.py cov  TEST [auth]   the breakages a test passes through
    python3 test/gardening/breakages.py kill TEST [auth]   tries those, at most 150 of them, and lists what goes unnoticed

TEST is a .test file, or a Python test that needs nothing but the two programs. All breakages are in one build: `build` wraps
each `if`, each simple statement and each `return true/false` in a switch read from $QMUT, so nothing is compiled again.

What goes unnoticed is often fine (limits, clean-up, messages). Look for a test that claims something and passes while
just that is broken. Every run has its own loopback, so ports never clash, and ends with its children; that needs Linux and root.
"""

import fcntl
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RELEASE, BUILD = ROOT / "build/release", ROOT / "build/breakages"
SOURCES, MAP = BUILD / "broken_src", BUILD / "breakages.tsv"

HEADER = r"""#pragma once
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
struct QMState {
	int id = 0;
	unsigned char *hit = nullptr;
	QMState() {
		if (auto text = getenv("QMUT")) id = atoi(text);
		if (auto file = getenv("QMUT_COV")) {
			int fd = open(file, O_RDWR | O_CREAT, 0644);
			if (fd >= 0 && ftruncate(fd, 65536) == 0) {
				auto map = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
				if (map != MAP_FAILED) hit = static_cast<unsigned char *>(map);
			}
		}
	}
};
inline QMState &QM() { static QMState state; return state; }
inline bool QMI(int id, bool v) { auto &s = QM(); if (s.hit) s.hit[id] = 1; return s.id == id ? !v : v; }
inline bool QMS(int id) { auto &s = QM(); if (s.hit) s.hit[id] = 1; return s.id != id; }
"""

NAME = r"[A-Za-z_]\w*"
TARGET = rf"{NAME}(?:(?:\.|->|::){NAME}|\[[^\]=]*\]|\(\))*"
STATEMENT = re.compile(rf"^(\s+)({TARGET}(?: = [^;]*|\([^;]*\));)$")
NOT_A_STATEMENT = re.compile(
    rf"\s*(return|throw|D_ASSERT|static_assert|QUACKAPI_|case|lock|guard)\b|\s*{NAME}\(\) = (default|delete)"
)
RETURN = re.compile(r"^(\s+)return (true|false);$")


def closing(text, i):
    """The position of the bracket that closes the one at i."""
    depth = 0
    while True:
        c = text[i]
        if c == '"' and text[i - 1] == "R":
            end = ")" + re.match(r'"([^(]*)\(', text[i:])[1] + '"'
            i = text.index(end, i) + len(end)
            continue
        if c == '"' or (c == "'" and not text[i - 1].isdigit()):
            i += 1
            while text[i] != c:
                i += 2 if text[i] == "\\" else 1
        elif c in "()":
            depth += 1 if c == "(" else -1
            if depth == 0:
                return i
        i += 1


def break_file(name, text, rows):
    raw = [m.span() for m in re.finditer(r'R"(\w*)\(.*?\)\1"', text, re.S)]
    edits = []

    def add(line, what):
        rows.append((len(rows) + 1, name, line, " ".join(what.split())[:160]))
        return len(rows)

    def in_raw(at):
        return any(a <= at < b for a, b in raw)

    for m in re.finditer(r"\bif \(", text):
        start = m.end() - 1
        before = text[text.rfind("\n", 0, start) + 1 : start].lstrip()
        if in_raw(start) or before.startswith(("//", "*", "#")):
            continue
        end = closing(text, start)
        condition = text[start + 1 : end]
        plain = re.sub(r'"(\\.|[^"])*"|\'.\'', "", condition)
        if (";" in plain and "[" not in condition) or re.match(r"\s*(const )?[\w:<>]+ ?[&*]? ?\w+ = ", condition):
            continue
        number = add(text.count("\n", 0, start) + 1, f"if ({condition})")
        edits += [(start + 1, start + 1, f"QMI({number}, static_cast<bool>("), (end, end, "))")]

    at, previous = 0, ""
    for number, line in enumerate(text.split("\n"), 1):
        if not in_raw(at) and re.search(r"[;{}:]\s*$|^\s*//|^\s*$", previous):
            if m := RETURN.match(line):
                start = at + line.index("return ") + 7
                edits.append((start, at + len(line) - 1, f"QMI({add(number, line)}, {m[2]})"))
            elif (m := STATEMENT.match(line)) and not NOT_A_STATEMENT.match(line):
                if line.count("(") == line.count(")") and "{" not in line:
                    start, end = at + len(m[1]), at + len(line)
                    edits += [(start, start, f"if (QMS({add(number, line)})) {{ "), (end, end, " }")]
        previous = line if line.strip() else previous
        at += len(line) + 1

    done, parts = 0, [f'#include "{SOURCES}/breakages.hpp"\n#line 1 "{name}"\n']
    for start, end, new in sorted(edits, key=lambda e: e[0]):
        if start >= done:
            parts += [text[done:start], new]
            done = end
    return "".join(parts) + text[done:]


def build():
    """A copy of the release build whose static quackapi is compiled from the broken sources."""
    shutil.rmtree(BUILD, ignore_errors=True)
    subprocess.run(["cp", "-a", RELEASE, BUILD], check=True)
    SOURCES.mkdir()
    (SOURCES / "breakages.hpp").write_text(HEADER)
    rows = []
    for file in sorted((ROOT / "src").glob("*.cpp")):
        (SOURCES / file.name).write_text(break_file(file.name, file.read_text(), rows))
    MAP.write_text("".join("\t".join(map(str, row)) + "\n" for row in rows))
    ninja = (BUILD / "build.ninja").read_text()
    ninja = re.sub(
        r"build extension/quackapi/CMakeFiles/quackapi_extension\.dir/src/\w+\.cpp\.o:.*?\n\n",
        lambda m: m[0].replace(f"{ROOT}/src/", f"{SOURCES}/", 1).replace("-O3", "-O1"),
        ninja,
        flags=re.S,
    )
    # Never configure again: that would bring the real sources back.
    ninja = re.sub(r"^build build\.ninja: RERUN_CMAKE.*?\n(?=\n)", "", ninja, flags=re.S | re.M)
    (BUILD / "build.ninja").write_text(ninja)
    subprocess.run(["ninja", "-C", BUILD, "duckdb", "unittest"], check=True)
    print(f"{len(rows)} breakages in {BUILD}")


def slot():
    """At most six runs at once on this machine, however many gardeners there are: a busy machine fails good tests."""
    while True:
        for k in random.sample(range(6), 6):
            file = open(f"{tempfile.gettempdir()}/breakages_slot{k}", "w")
            try:
                fcntl.flock(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return file
            except OSError:
                file.close()
        time.sleep(0.05)


def run(test, number=0, coverage=None, limit=300):
    command = ["python3", test, f"{BUILD}/duckdb", "quackapi"]
    if test.endswith(".test"):
        path = str(Path(test).resolve().relative_to(ROOT))
        command = [f"{BUILD}/test/unittest", "--temp-dir-destroy", "always", path]
    env = {"DUCKDB_TEST_CONFIG": "test/sql_errors_fail.json", **os.environ}
    env |= {"LD_LIBRARY_PATH": f"{BUILD}/src", "QMUT": str(number)}
    if coverage:
        env["QMUT_COV"] = coverage
    hold = slot()
    with tempfile.TemporaryDirectory(prefix="breakages", ignore_cleanup_errors=True) as home:
        inside = [
            "unshare",
            "-npf",
            "--kill-child",
            "--mount-proc",
            "bash",
            "-c",
            'ip link set lo up; exec "$@"',
            "x",
            *command,
        ]
        try:
            done = subprocess.run(
                inside, cwd=ROOT, env=env | {"HOME": home, "TMPDIR": home}, capture_output=True, timeout=limit
            )
            code, output = done.returncode, (done.stdout + done.stderr).decode(errors="replace")
        except subprocess.TimeoutExpired:
            code, output = 124, "out of time"
    hold.close()
    if "No tests ran" in output:
        sys.exit(f"no such test: {test}")
    return code, output


def main(command, *args):
    if command == "build":
        return build()
    known = {int(n): (f, int(line), what) for n, f, line, what in (r.split("\t") for r in MAP.read_text().splitlines())}

    def chosen(numbers, places):
        if not places:
            return sorted(numbers)
        found = set()
        for place in places:
            file, _, lines = place.partition(":")
            first, _, last = lines.partition("-")
            span = range(int(first or 0), int(last or first or 10**9) + 1)
            found |= {n for n in numbers if known[n][0] == f"quackapi_{file}.cpp" and known[n][1] in span}
        return sorted(found)

    def show(numbers):
        for n in numbers:
            print("{} {}:{} {}".format(n, *known[n]))

    if command == "at":
        return show(chosen(known, args))
    test, *rest = args
    if command == "run":
        code, output = run(test, int(rest[0]) if rest else 0)
        print(output[-5000:], "PASS" if code == 0 else f"FAIL {code}")
        return sys.exit(code)
    with tempfile.NamedTemporaryFile() as file:
        started = time.time()
        code, output = run(test, coverage=file.name)
        seconds = time.time() - started
        touched = Path(file.name).read_bytes()
    if code:
        sys.exit(f"{test} fails with nothing broken:\n{output[-2000:]}")
    numbers = chosen({n for n in known if n < len(touched) and touched[n]}, rest)
    if command == "cov":
        return show(numbers)
    tried = numbers if len(numbers) <= 150 else [numbers[k * len(numbers) // 150] for k in range(150)]
    with ThreadPoolExecutor(3) as pool:
        codes = list(pool.map(lambda n: run(test, n, limit=max(30, seconds * 6))[0], tried))
    missed = [n for n, code in zip(tried, codes) if code == 0]
    print(f"{len(tried)} of {len(numbers)} breakages tried, {len(tried) - len(missed)} noticed. Not noticed:")
    show(missed)


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in ("build", "at", "run", "cov", "kill"):
        sys.exit(__doc__)
    main(*sys.argv[1:])
