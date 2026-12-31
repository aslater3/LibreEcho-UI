import tempfile,subprocess as sp,socket,threading,json
from pathlib import Path
base=Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory(prefix='oc-') as folder:
    root=Path(folder)
    src='''#include <string.h>
#include "json.h"
#include "adapter.h"
#undef LE_ADAPTER_AUDIO_SOCK
#undef LE_ADAPTER_NETWORK_SOCK
#undef LE_ADAPTER_TIMER_SOCK
#define LE_ADAPTER_AUDIO_SOCK "audio"
#define LE_ADAPTER_TIMER_SOCK "timer"
#define LE_ADAPTER_NETWORK_SOCK "network"
'''+(base/'ports/octave/setup.h').read_text().replace('/run/libreecho/log.sock','log')+'\nint main(void){return octave_ready();}\n'
    sp.run(['cc','-Isrc','-Isrc/adapter','-x','c','-','src/adapter/adapter_client.c','src/log.c','src/json.c','-o',str(root/'gate')],input=src.encode(),cwd=base,check=True)
    def serve(name,data):
        sock=socket.socket(socket.AF_UNIX);sock.bind(str(root/name));sock.listen(5)
        def run():
            while True:
                c,_=sock.accept()
                with c:
                    msg=json.loads(c.recv(4096));assert msg['cmd']=='status'
                    c.sendall((json.dumps(dict(v=1,id=msg['id'],ok=True,data=data))+'\n').encode())
        threading.Thread(target=run,daemon=True).start()
    def check(code):
        got=sp.run(['./gate'],cwd=root,timeout=5).returncode
        assert got==code,(got,code)
    check(1);serve('log',{});check(2);serve('timer',dict(timers=[]));check(3)
    audio=dict(diagnostic=True,muted=True,playback_available=False,volume=1)
    serve('audio',audio);check(4)
    net=dict(state='connected',ip='192.0.2.5',gateway='');serve('network',net);check(4)
    net['gateway']='192.0.2.1';check(0);audio['muted']=False;check(3)
    print('PASS real adapter protocol with fixture peers: missing, no gateway, healthy, unsafe audio')
