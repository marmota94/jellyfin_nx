"""Drive downloads and schedule an offline stop/delete/relaunch/retry session.

Only SD/server evidence can declare this check PASS. The wireless service may
reject the radio change; such a run is not an offline hardware pass.
"""
import argparse,json,time
import control
p=argparse.ArgumentParser();p.add_argument('--prepare-only',action='store_true');args=p.parse_args()
media=json.loads((control.work/'automation/media.json').read_text())
out=control.work/'automation/offline-host.jsonl'
started=time.monotonic()
def record(row):
    row['host_monotonic']=time.monotonic()
    with out.open('a') as f:f.write(json.dumps(row)+'\n')
    print(json.dumps(row),flush=True)
def command(action,**args):
    code,_=control.remote({'command':'Test','action':action,**args});assert code==202
def download(name):
    item=next(x for x in media if x['name']==name)
    command('download',item=item['id'],name=item['name'])
    deadline=time.monotonic()+90;busy=False
    while time.monotonic()<deadline:
        _,state=control.remote();busy=busy or state.get('download_busy',False)
        record({'event':'download_status','item':item['id'],'status':state})
        if busy and not state.get('download_busy'):break
        time.sleep(1)
    else:raise RuntimeError('Download did not complete')
    return item['name']+' ['+item['id']+'].mp4'
control.mode()
control.remote({'command':'Stop'})
prepared=control.work/'automation/prepared-downloads.json'
existing=json.loads(prepared.read_text()) if prepared.exists() else {}
if existing:
    command('snapshot');time.sleep(.25)
    _,logs=control.remote(path='test-log')
    snapshots=[]
    for line in logs.get('events','').splitlines():
        try:row=json.loads(line)
        except ValueError:continue
        if row.get('event')=='snapshot':snapshots.append(row)
    names={x['name'] for x in snapshots[-1].get('files',[]) if x.get('bytes',0)>0} if snapshots else set()
    if not all(existing.get(k) in names for k in ['filename','guard']):existing={}
filename=existing.get('filename') or download('NX Disposable Video')
guard=existing.get('guard') or download('NX Completed Guard')
prepared.write_text(json.dumps({'filename':filename,'guard':guard},indent=2)+'\n')
command('unrelated_part')
command('snapshot')
if args.prepare_only:
    record({'event':'downloads_prepared','filename':filename,'guard':guard})
    raise SystemExit(0)
control.mode(fail_sync=True)
# The next boot remains offline until its scheduled reconnect. The normal retry
# timer and sync implementation are left untouched.
next_boot=[{'at':2,'action':'snapshot'}, {'at':5,'action':'wireless','enabled':True},
           {'at':9,'action':'snapshot'},{'at':20,'action':'snapshot'},
           {'at':65,'action':'snapshot'},{'at':80,'action':'snapshot'}]
steps=[{'at':0,'action':'wireless','enabled':False},
       {'at':4,'action':'play_offline','name':filename},
       {'at':10,'action':'seek','seconds':73.25},
       {'at':13,'action':'snapshot'},{'at':14,'action':'stop'},
       {'at':16,'action':'delete','name':filename},{'at':17,'action':'snapshot'},
       {'at':18,'action':'boot_script','steps':next_boot},{'at':19,'action':'relaunch'}]
command('schedule',steps=steps)
record({'event':'offline_schedule_sent','filename':filename,'guard':guard,'distinctive_seek':73.25})
deadline=time.monotonic()+240;failed_seen=False;success_seen=False;failure_time=0
while time.monotonic()<deadline:
    events=[]
    for line in (control.server/'requests.jsonl').read_text().splitlines():
        try:event=json.loads(line)
        except ValueError:continue
        if event.get('monotonic',0)>=started:events.append(event)
    failures=[x for x in events if x.get('event')=='end' and x.get('status')==503 and x.get('injected')]
    if failures:
        if not failed_seen:
            failed_seen=True;failure_time=failures[0]['monotonic'];record({'event':'failed_sync_response_seen'})
            control.mode()
    if failed_seen and any(x.get('event')=='end' and x.get('status')==204 and x.get('monotonic',0)>failure_time and
        any(s.get('event')=='start' and s.get('path')=='/Sessions/Playing/Stopped' and s.get('request')==x.get('request') for s in events)
        for x in events[-300:]):
        success_seen=True;record({'event':'successful_stop_response_seen','note':'Check its position and pending state in captured logs.'});break
    time.sleep(1)
record({'event':'offline_driver_finished','failed_sync_seen':failed_seen,'success_response_seen':success_seen,
    'note':'Requires actual radio disconnection and offline relaunch evidence, matching server position and cleared pending state.'})
