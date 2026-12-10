from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
import http.client,json,threading,time,ssl
from datetime import datetime,timezone
from pathlib import Path
from urllib.parse import urlsplit
root=Path(__file__).resolve().parents[2]/'build/hardware-tests/8db52b7-verification/test-server'
lock=threading.Lock();seq=0
def log(row):
    row['utc']=datetime.now(timezone.utc).isoformat();row['monotonic']=time.monotonic()
    with lock:
        with (root/'requests.jsonl').open('a',encoding='utf-8') as f:f.write(json.dumps(row)+'\n')
class Handler(BaseHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def log_message(self,*args):pass
    def do_GET(self):self.handle_request()
    def do_HEAD(self):self.handle_request()
    def do_POST(self):self.handle_request()
    def handle_request(self):
        global seq
        with lock:seq+=1;identifier=seq
        path=urlsplit(self.path).path
        try:mode=json.loads((root/'mode.json').read_text())
        except (OSError,ValueError):mode={}
        log({'event':'start','request':identifier,'method':self.command,'path':path})
        length=int(self.headers.get('Content-Length','0'));body=self.rfile.read(length) if length else None
        if body and path.startswith('/Sessions/Playing'):
            try:
                data=json.loads(body);log({'event':'progress','request':identifier,'path':path,**{k:data[k] for k in ['ItemId','PositionTicks','IsPaused','EventName'] if k in data}})
            except ValueError:pass
        if mode.get('fail_sync') and path=='/Sessions/Playing/Stopped':
            self.send_response(503);self.send_header('Content-Length','0');self.end_headers()
            log({'event':'end','request':identifier,'status':503,'injected':True});return
        delay=float(mode.get('lyrics_delay',0)) if path.endswith('/Lyrics') else 0
        if mode.get('slow_play') and '/Items/' in path and not any(s in path for s in ['/Images/','/Download','/PlaybackInfo']):delay=float(mode['slow_play'])
        if delay:time.sleep(delay)
        headers={k:v for k,v in self.headers.items() if k.lower() not in ['host','connection','transfer-encoding']}
        headers['Host']='127.0.0.1:8097'
        conn=http.client.HTTPConnection('127.0.0.1',8097,timeout=90)
        try:
            conn.request(self.command,self.path,body,headers);response=conn.getresponse()
            self.send_response(response.status)
            for k,v in response.getheaders():
                if k.lower() not in ['connection','transfer-encoding','server','date']:self.send_header(k,v)
            if response.getheader('Content-Length') is None:self.send_header('Connection','close');self.close_connection=True
            self.end_headers();sent=0
            while self.command!='HEAD':
                chunk=response.read(65536)
                if not chunk:break
                self.wfile.write(chunk);self.wfile.flush();sent+=len(chunk)
                if mode.get('download_delay') and path.endswith('/Download'):time.sleep(float(mode['download_delay']))
            log({'event':'end','request':identifier,'status':response.status,'bytes':sent})
        except (OSError,http.client.HTTPException):
            log({'event':'disconnect','request':identifier});self.close_connection=True
        finally:conn.close()
context=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
context.load_cert_chain(root/'localhost.crt',root/'localhost.key')
class Server(ThreadingHTTPServer):
    def get_request(self):
        client,address=self.socket.accept()
        try:
            result=context.wrap_socket(client,server_side=True)
            log({'event':'tls_connected','peer':address[0],'version':result.version()})
            return result,address
        except ssl.SSLError as error:
            log({'event':'tls_failed','peer':address[0],'reason':str(error)})
            client.close()
            raise
server=Server(('0.0.0.0',8443),Handler)
print('Local regression HTTPS server listening on 8443',flush=True)
server.serve_forever()
