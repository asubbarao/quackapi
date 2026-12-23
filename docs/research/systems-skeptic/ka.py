import socket, time, urllib.request, http.client, subprocess, json, sys, os, signal, psutil
def get(url, timeout=60):
    t=time.time()
    try:
        r=urllib.request.urlopen(url, timeout=timeout); code=r.status; r.read()
    except Exception as e: code=type(e).__name__
    return code, round((time.time()-t)*1000,1)
configs = {
 "default": "",
 "worker_threads=256": ", worker_threads := 256",
 "keep_alive_timeout_sec=1": ", keep_alive_timeout_sec := 1",
 "keep_alive_max_count=1": ", keep_alive_max_count := 1",
 "tuned: workers=256, ka_timeout=2, read_timeout=5": ", worker_threads := 256, keep_alive_timeout_sec := 2, read_timeout_sec := 5",
 "workers=1024, ka_timeout=2, read_timeout=5": ", worker_threads := 1024, keep_alive_timeout_sec := 2, read_timeout_sec := 5",
}
port=8020; out=[]
for name, extra in configs.items():
    port+=1
    p=subprocess.Popen([sys.executable,"serve_quack.py",":memory:",str(port),"access_log := false, http_client := 'httplib'"+extra,"hello.sql"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    base=f"http://127.0.0.1:{port}"
    for _ in range(100):
        if get(base+"/hello",2)[0]==200: break
        time.sleep(0.3)
    row={"config":name}
    pr=psutil.Process(p.pid); row["threads"]=pr.num_threads(); row["rss_mb"]=round(pr.memory_info().rss/1e6)
    for n in (32, 200, 1000):
        conns=[]
        try:
            for _ in range(n):
                c=http.client.HTTPConnection("127.0.0.1",port,timeout=15); c.request("GET","/hello"); c.getresponse().read(); conns.append(c)
            row[f"{n}_idle_keepalive"]=get(base+"/hello",45)
        except Exception as e: row[f"{n}_idle_keepalive"]=("setup failed at %d: %s"%(len(conns),type(e).__name__))
        for c in conns: c.close()
        time.sleep(1.5)
    socks=[socket.create_connection(("127.0.0.1",port)) for _ in range(300)]
    time.sleep(0.3); row["300_silent"]=get(base+"/hello",45)
    for s in socks: s.close()
    time.sleep(1.5)
    socks=[socket.create_connection(("127.0.0.1",port)) for _ in range(300)]
    for s in socks: s.send(b"GET /hello HTTP/1.1\r\nHost: x\r\n")
    time.sleep(0.3); row["300_half_sent"]=get(base+"/hello",45)
    for s in socks: s.close()
    time.sleep(1.5)
    r=subprocess.run(["oha","-z","4s","-c","32","--no-tui","--output-format","json",base+"/hello"],capture_output=True,text=True); j=json.loads(r.stdout)
    row["hello_c32_rps"]=round(j["summary"]["requestsPerSec"]); row["p99_ms"]=round(j["latencyPercentiles"]["p99"]*1000,1)
    print(json.dumps(row),flush=True); out.append(row); p.kill()
json.dump(out,open("ka_results.json","w"),indent=1)
