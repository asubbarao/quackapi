"""Ten slow endpoints: each POST waits 0.3 s, then answers with a price."""
import http.server,json,time,sys
class H(http.server.BaseHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def do_POST(s):
        t=time.time(); b=json.loads(s.rfile.read(int(s.headers.get('Content-Length',0))) or '{}'); time.sleep(.3)
        r=json.dumps({"path":s.path,"price":b.get("n",0)*10,"started":t}).encode()
        s.send_response(200); s.send_header('Content-Type','application/json'); s.send_header('Content-Length',str(len(r))); s.end_headers(); s.wfile.write(r)
    def log_message(s,*a): pass
class S(http.server.ThreadingHTTPServer): request_queue_size=128
S(('127.0.0.1',int(sys.argv[1])),H).serve_forever()
