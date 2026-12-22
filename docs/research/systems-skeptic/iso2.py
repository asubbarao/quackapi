import socket, time, threading, urllib.request, json, http.client, collections
def get(url, timeout=60):
    t=time.time()
    try:
        r=urllib.request.urlopen(url, timeout=timeout); code=r.status; r.read()
    except urllib.error.HTTPError as e: code=e.code
    except Exception as e: code=type(e).__name__
    return code, round((time.time()-t)*1000,1)
for name, port in (("quackapi",8002),("fastapi",8004)):
    base=f"http://127.0.0.1:{port}"; print("==",name)
    # T1c: N keep-alive clients that made one request and now idle (browser-like)
    for n in (32, 64):
        conns=[]
        for _ in range(n):
            c=http.client.HTTPConnection("127.0.0.1",port,timeout=30); c.request("GET","/hello"); c.getresponse().read(); conns.append(c)
        print(f"T1c {n} idle keep-alive clients -> new client GET hello:", get(base+"/hello", 45))
        for c in conns: c.close()
        time.sleep(1)
    # T5: 400 concurrent slow requests (each ~1.5s+)
    res=collections.Counter(); lat=[]
    def w():
        code,ms=get(base+"/heavy?n=600000000", 120); res[code]+=1; lat.append(ms)
    th=[threading.Thread(target=w) for _ in range(400)]
    t0=time.time()
    for t in th: t.start()
    time.sleep(1); print("T5 hello while 400 slow in flight:", get(base+"/hello", 60))
    for t in th: t.join()
    lat.sort(); print("T5 400 concurrent slow:", dict(res), "wall_s", round(time.time()-t0,1), "max_ms", lat[-1])
    # 500 body on conflict
    def b():
        try:
            r=urllib.request.urlopen(urllib.request.Request(base+"/bump",method="POST")); r.read()
        except urllib.error.HTTPError as e:
            bodies.add((e.code, e.read()[:300]))
    bodies=set(); th=[threading.Thread(target=b) for _ in range(32)]
    for t in th: t.start()
    for t in th: t.join()
    print("T6 conflict bodies:", list(bodies)[:2])
