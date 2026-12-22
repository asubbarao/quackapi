import json, subprocess, sys, psutil
stacks = {"quackapi": 8000, "fastapi": 8001}
scen = {
 "hello": ["http://127.0.0.1:{p}/hello"],
 "item": ["--urls-from-file", "urls_{p}.txt"],
 "search100": ["http://127.0.0.1:{p}/search?category=toys&limit=100"],
 "search1000": ["http://127.0.0.1:{p}/search?category=toys&limit=1000"],
 "stats": ["http://127.0.0.1:{p}/stats"],
 "order": ["-m", "POST", "-T", "application/json", "-d", '{{"item_id":5,"qty":3,"note":"bench"}}', "http://127.0.0.1:{p}/orders"],
}
only = sys.argv[1:] 
def rss(port):
    for pr in psutil.process_iter(['pid']):
        try:
            if any(c.laddr.port == port and c.status == 'LISTEN' for c in pr.net_connections()):
                return round(pr.memory_info().rss / 1e6), pr.num_threads()
        except Exception: pass
out = []
for s, args in scen.items():
    if only and s not in only: continue
    for conc in (1, 32, 128):
        for name, p in stacks.items():
            a = [x.format(p=p) for x in args]
            r = subprocess.run(["oha", "-z", "6s", "-c", str(conc), "--no-tui", "--output-format", "json", *a], capture_output=True, text=True)
            j = json.loads(r.stdout)
            sc = j["statusCodeDistribution"]; ok = sum(v for k, v in sc.items() if k.startswith("2")); tot = sum(sc.values())
            row = dict(scenario=s, conc=conc, stack=name, rps=round(j["summary"]["requestsPerSec"]), p50=round(j["latencyPercentiles"]["p50"]*1000, 2),
                       p99=round(j["latencyPercentiles"]["p99"]*1000, 2), ok=ok, non2xx=tot-ok, errs=sum(j.get("errorDistribution", {}).values()), rss_mb_threads=rss(p))
            print(json.dumps(row), flush=True); out.append(row)
json.dump(out, open("results.json" if not only else "results_part.json", "w"), indent=1)
