import socket, time, threading, urllib.request, json, statistics, sys, subprocess
def get(url, timeout=60):
    t=time.time()
    try:
        r=urllib.request.urlopen(url, timeout=timeout); code=r.status; r.read()
    except urllib.error.HTTPError as e: code=e.code
    except Exception as e: code=type(e).__name__
    return code, round((time.time()-t)*1000,1)
def oha(args):
    r=subprocess.run(["oha","--no-tui","--output-format","json",*args],capture_output=True,text=True); j=json.loads(r.stdout)
    return dict(rps=round(j["summary"]["requestsPerSec"]), p50=round(j["latencyPercentiles"]["p50"]*1000,2), p99=round(j["latencyPercentiles"]["p99"]*1000,2), codes=j["statusCodeDistribution"], errs=j["errorDistribution"])
for name, port, hello in (("quackapi",8002,"/hello"),("fastapi",8004,"/hello")):
    base=f"http://127.0.0.1:{port}"
    print("==",name)
    # T1: idle sockets
    for n in (32, 40):
        socks=[socket.create_connection(("127.0.0.1",port)) for _ in range(n)]
        time.sleep(0.5)
        print(f"T1 {n} idle silent connections open -> GET hello:", get(base+hello, timeout=45))
        for s in socks: s.close()
        time.sleep(1)
    # T1b: slow headers
    socks=[socket.create_connection(("127.0.0.1",port)) for _ in range(40)]
    for s in socks: s.send(b"GET /hello HTTP/1.1\r\nHost: x\r\n")
    time.sleep(0.5)
    print("T1b 40 half-sent requests -> GET hello:", get(base+hello, timeout=45))
    for s in socks: s.close()
    time.sleep(1)
    # T2: HOL under heavy analytics
    print("T2 baseline hello c=8:", oha(["-z","4s","-c","8",base+hello]))
    th=[threading.Thread(target=get,args=(base+"/heavy?n=3000000000",)) for _ in range(4)]
    for t in th: t.start()
    time.sleep(0.3)
    print("T2 hello c=8 during 4 heavy scans:", oha(["-z","2500ms","-c","8",base+hello]))
    for t in th: t.join()
    # T6: write conflict
    print("T6 bump c=32:", oha(["-z","3s","-c","32","-m","POST",base+"/bump"]))
    print("T6 bump c=1:", oha(["-z","2s","-c","1","-m","POST",base+"/bump"]))
