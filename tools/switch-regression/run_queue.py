import json,time
import control
out=control.work/'automation/queue-host.jsonl'
run_id=time.time_ns()
media=json.loads((control.work/'automation/media.json').read_text())
track=next(x for x in media if x['type']=='Audio')
def record(row):
    row['run_id']=run_id
    row['host_monotonic']=time.monotonic()
    with out.open('a') as f:f.write(json.dumps(row)+'\n')
    print(json.dumps(row),flush=True)
def send(body):
    code,_=control.remote(body);record({'event':'receipt','http':code,'command':body})
    assert code in [202,429]
record({'event':'start','note':'Host-generated stress requests use the same authenticated API as the paired phone.'})
control.mode(slow_play=6)
control.remote({'command':'Test','action':'hold_poll','seconds':3})
time.sleep(.25)
send({'command':'Play','id':track['id']})
for i in range(63):send({'command':'Seek','seconds':1+i/100})
deadline=time.monotonic()+8
while time.monotonic()<deadline:
    _,state=control.remote()
    if state.get('job_busy') and state.get('deferred')==63:break
    time.sleep(.1)
else:raise RuntimeError('Did not establish 63 deferred commands')
record({'event':'deferred_full','status':state})
for i in range(64,144):send({'command':'Seek','seconds':1+i/100})
deadline=time.monotonic()+45
while time.monotonic()<deadline:
    _,state=control.remote()
    record({'event':'status','status':state})
    if not state.get('job_busy') and not state.get('deferred'):break
    time.sleep(1)
control.mode()
time.sleep(2)
record({'event':'sending_complete','note':'PASS requires comparing receipts to SD dispatches and finding a poll with incoming > room > 0.'})
