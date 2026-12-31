"""How fast Quackapi and FastAPI answer the shop's nested GraphQL query, with the same two cores for each.

    python graphql_speed.py --duckdb DUCKDB --extension quackapi.duckdb_extension [--repeats 100] [--output pairs.csv]

Both servers stay up on cores 0 and 1, and oha (https://github.com/hatoo/oha) sends requests from core 3. In every
repeat each server gets half a second of warmup and two seconds of load, one after the other, in a random order.
"""

import argparse
import csv
import json
import math
import random
import statistics
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).parent
PORTS = {"quackapi": 29381, "fastapi": 29382}
ESSAYS = "essays(limit: 100) { id title words published author { name } }"
QUERY = json.dumps({"query": "{ authors(limit: 20) { name " + ESSAYS + " } }"})
JSON = {"Content-Type": "application/json"}


def ask(port):
    """The answer without the order of an author's essays, which the query leaves open."""
    request = urllib.request.Request(f"http://127.0.0.1:{port}/graphql", QUERY.encode(), JSON)
    with urllib.request.urlopen(request, timeout=20) as response:
        authors = json.load(response)["data"]["authors"]
    return [(author["name"], sorted(map(str, author["essays"]))) for author in authors]


def wait_for(port):
    for _ in range(200):
        try:
            return ask(port)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError(f"nothing answers on port {port}")


def load(oha, port, duration):
    command = ["taskset", "-c", "3", oha, "--no-tui", "--output-format", "json", "-z", duration, "-c", "8"]
    command += ["-m", "POST", "-T", "application/json", "-d", QUERY, f"http://127.0.0.1:{port}/graphql"]
    result = json.loads(subprocess.run(command, capture_output=True, text=True, check=True).stdout)
    answers = result["statusCodeDistribution"].get("200", 0)
    percentiles = result["latencyPercentiles"]
    return answers / result["summary"]["total"], percentiles["p50"] * 1000, percentiles["p99"] * 1000


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("--extension", required=True)
    parser.add_argument("--oha", default="oha")
    parser.add_argument("--repeats", type=int, default=100)
    parser.add_argument("--output", default="pairs.csv")
    arguments = parser.parse_args()

    pin = ["taskset", "-c", "0,1"]
    shell = [str(Path(arguments.duckdb).resolve()), "-unsigned", "-no-agent", "-bail", "-init", "/dev/null", ":memory:"]
    script = f"LOAD '{Path(arguments.extension).resolve()}';\n{(HERE / 'app.sql').read_text()}\n"
    script += f"FROM quackapi_serve({PORTS['quackapi']}, http_client := 'httplib', access_log := false);\n"
    quackapi = subprocess.Popen([*pin, *shell], cwd=HERE, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)
    uvicorn = [sys.executable, "-m", "uvicorn", "app:app", "--port", str(PORTS["fastapi"]), "--workers", "2"]
    fastapi = subprocess.Popen([*pin, *uvicorn, "--no-access-log", "--log-level", "error"], cwd=HERE)
    try:
        quackapi.stdin.write(script)
        quackapi.stdin.flush()
        if wait_for(PORTS["quackapi"]) != wait_for(PORTS["fastapi"]):
            raise RuntimeError("the two servers answer differently")
        rates = {"quackapi": [], "fastapi": []}
        with open(arguments.output, "w", newline="") as output:
            rows = csv.writer(output)
            rows.writerow(["repeat", "place", "server", "rps", "p50_ms", "p99_ms"])
            for repeat in range(1, arguments.repeats + 1):
                for place, server in enumerate(random.sample(list(PORTS), 2)):
                    load(arguments.oha, PORTS[server], "500ms")
                    measured = load(arguments.oha, PORTS[server], "2s")
                    rates[server].append(measured[0])
                    rows.writerow([repeat, place, server, *measured])
    finally:
        quackapi.kill()
        fastapi.terminate()
        fastapi.wait()

    ratios = sorted(q / f for q, f in zip(rates["quackapi"], rates["fastapi"]))
    edge = max(1, math.floor(len(ratios) / 2 - 0.98 * math.sqrt(len(ratios))))
    for server, values in rates.items():
        print(f"{server}: {statistics.median(values):.0f} a second")
    print(f"ratio: {statistics.median(ratios):.2f} ({ratios[edge - 1]:.2f} to {ratios[-edge]:.2f})")


if __name__ == "__main__":
    main()
