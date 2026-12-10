"""Observe the real failed and successful offline POSTs; leave app retry intact."""
import json,time
import control
from analyze import rows
out=control.work/'automation/sync-observer.jsonl'
starts=[x for x in rows(control.work/'automation/offline-host.jsonl') if x.get('event')=='offline_schedule_sent']
assert starts
started=starts[-1]['host_monotonic'];failed=None
deadline=time.monotonic()+300
def record(row):
    row['host_monotonic']=time.monotonic()
    with out.open('a') as f:f.write(json.dumps(row)+'\n')
    print(json.dumps(row),flush=True)
while time.monotonic()<deadline:
    events=[x for x in rows(control.server/'requests.jsonl') if x.get('monotonic',0)>=started]
    stops={x['request']:x for x in events if x.get('event')=='start' and x.get('path')=='/Sessions/Playing/Stopped'}
    failure=[x for x in events if x.get('event')=='end' and x.get('status')==503 and x.get('request') in stops]
    if failure and failed is None:
        failed=failure[0];record({'event':'failed_sync_seen','server_event':failed});control.mode()
    success=[x for x in events if failed and x.get('event')=='end' and x.get('status')==204 and x.get('monotonic',0)>failed['monotonic'] and x.get('request') in stops]
    if success:
        hit=success[0];request=stops[hit['request']]
        progress=next(x for x in events if x.get('event')=='progress' and x.get('request')==hit['request'])
        item=control.api('/Items/'+progress['ItemId']+'?UserId='+control.cfg['userId'])
        result={'event':'successful_sync_seen','posted_position_ticks':progress.get('PositionTicks'),
            'server_position_ticks':item.get('UserData',{}).get('PlaybackPositionTicks'),
            'retry_start_after_failed_response_seconds':round(request['monotonic']-failed['monotonic'],4),
            'server_event':hit}
        (control.work/'automation/server-resume-result.json').write_text(json.dumps(result,indent=2)+'\n')
        record(result);break
    time.sleep(1)
else:record({'event':'timeout','failed_sync_seen':failed is not None})
