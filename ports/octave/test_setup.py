import subprocess as sp,os,json,socket,tempfile,secrets,threading,time,http.client,runpy
from pathlib import Path as P
base=P.cwd()

q='qemu-aarch64'
with tempfile.TemporaryDirectory(dir=os.environ.get('RUNNER_TEMP',os.environ.get('TMPDIR'))) as d:
 os.chdir(d);os.umask(0o077);P('xx/libreecho').mkdir(parents=True)
 raw=(base/'root/usr/bin/libreecho-web').read_bytes();assert b'/run/libreecho/' in raw
 # Only the temporary copy's socket directory is relocated. No host services used.
 P('web').write_bytes(raw.replace(b'/run/libreecho/',b'./xx/libreecho/'));P('web').chmod(0o700)
 log=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);log.bind('xx/libreecho/log.sock')
 with socket.socket() as sk:sk.bind(('127.0.0.1',0));port=sk.getsockname()[1]
 calls=[]
 def serve(name,reply):
  sk=socket.socket(socket.AF_UNIX);sk.bind('xx/libreecho/'+name+'.sock');sk.listen(10)
  def run():
   while True:
    c,_=sk.accept()
    with c:
     try:
      msg=json.loads(c.recv(4096));calls.append((name,msg['cmd']));c.sendall((json.dumps(dict(v=1,id=msg['id'],ok=True,data=reply))+'\n').encode())
     except (OSError,ValueError):pass
  threading.Thread(target=run,daemon=True).start()
 serve('network',dict(state='connected',ip='192.0.2.5',gateway='192.0.2.1',ssid='fixture'));serve('audio',dict(volume=1,muted=True,diagnostic=True,playback_available=False))
 headers={'Content-Type':'application/json'}
 def req(path,body=None):
  h=http.client.HTTPConnection('127.0.0.1',port,timeout=12);h.request('GET' if body is None else 'POST','/api/v1/'+path,None if body is None else json.dumps(body),headers);r=h.getresponse();data=json.loads(r.read());h.close();return r.status,data
 user=dict(username='fixture',password=secrets.token_hex(18));setup=dict(hostname=socket.gethostname(),volume=1,wake_word='Alexa',wake_sensitivity=60,local_only=True,diagnostic_telemetry=False,security='wpa2',ssid='fixture',password=secrets.token_hex(10))
 p=sp.Popen([q,'./web','--backend','linux','--listen',f'127.0.0.1:{port}','--web-root',str(base/'root/usr/local/share/libreecho/web'),'--config',d+'/runtime.json','--users-file',d+'/users.json'],stdout=sp.DEVNULL,stderr=sp.DEVNULL)
 try:
  for _ in range(80):
   try:r,j=req('config');break
   except ConnectionRefusedError:time.sleep(.1)
  headers['X-LibreEcho-CSRF']=j['data']['csrf_token'];r,j=req('auth/bootstrap',dict(user,password_confirm=user['password']));headers['Authorization']='Bearer '+j['data']['token'];headers['X-LibreEcho-CSRF']=req('config')[1]['data']['csrf_token']
  for status in (503,200):
   r,j=req('setup',setup);print('setup',r,j.get('error'),calls[-9:]);assert r==status
   assert P('runtime.json.setup-complete').exists()==(status==200)
   if status==503:serve('timer',dict(timers=[]))
  for _ in range(40):
   time.sleep(.15)
   if req('config')[1]['data']['setup_completed']: break
  else: raise AssertionError('parent server did not observe completion')
  print('PASS ARM64 wizard: missing timer refused, healthy fixture peers accepted and parent reloaded saved settings')
 finally:p.terminate();p.wait(timeout=5)
