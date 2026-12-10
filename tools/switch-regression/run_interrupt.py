"""Arm an abrupt exit after a real disposable download has received 8 MiB."""
import json,time
import control
media=json.loads((control.work/'automation/media.json').read_text())
item=next(x for x in media if x['name']=='NX Interrupt Download')
out=control.work/'automation/interrupt-host.jsonl'
control.mode(download_delay=.1)
for action in [
    {'command':'Test','action':'unrelated_part'},
    {'command':'Test','action':'interrupt_when_writing','bytes':8*1024*1024},
    {'command':'Test','action':'download','item':item['id'],'name':item['name']}]:
    code,_=control.remote(action);assert code==202
deadline=time.monotonic()+45
while time.monotonic()<deadline:
    try:
        code,state=control.remote()
        row={'event':'download_status','http':code,'status':state,'host_monotonic':time.monotonic()}
        with out.open('a') as f:f.write(json.dumps(row)+'\n')
        print(json.dumps(row),flush=True)
    except OSError:
        print('App connection closed. Reopen FTP and capture the .part before relaunch.',flush=True)
        break
    time.sleep(1)
control.mode()
