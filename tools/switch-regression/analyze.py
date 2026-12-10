"""Generate results from observed Switch dispatches and server intervals."""
import argparse,json
from pathlib import Path
root=Path(__file__).resolve().parents[2]/'build/hardware-tests/8db52b7-verification'
def rows(path):
    result=[]
    if path.exists():
        for line in path.read_text(encoding='utf-8').splitlines():
            try:result.append(json.loads(line))
            except ValueError:pass
    return result
def music():
    records=rows(root/'automation/music-switched-host.jsonl')
    complete=[r['run_id'] for r in records if r['event']=='complete' and r.get('pass')]
    if not complete:return {'status':'BLOCKED','reason':'No complete valid music-switch run; interrupted attempts remain in evidence.'}
    run=[r for r in records if r.get('run_id')==complete[-1]]
    active={};intervals=[]
    for row in rows(root/'test-server/requests.jsonl'):
        if row.get('event')=='start':active[row['request']]=row
        elif row.get('event')=='end' and row.get('status')==200 and row['request'] in active:
            start=active.pop(row['request']);intervals.append({**start,'end':row['monotonic'],'status':row['status']})
    details=[]
    for command in [r for r in run if r['event']=='command']:
        outcome=next(r for r in run if r['event']=='track_result' and r['iteration']==command['iteration'])
        requests=[r for r in intervals if command['host_monotonic']<=r['monotonic']<=outcome['host_monotonic'] and command['expected_item'] in r['path']]
        audios=[r for r in requests if '/Audio/' in r['path'] and '/stream.' in r['path']]
        lyrics=[r for r in requests if r['path'].endswith('/Lyrics')]
        pairs=[(a,l) for a in audios for l in lyrics if max(a['monotonic'],l['monotonic'])<min(a['end'],l['end'])]
        details.append({'iteration':command['iteration'],'item':command['expected_item'],
            'overlap_seconds':round(max((min(a['end'],l['end'])-max(a['monotonic'],l['monotonic']) for a,l in pairs),default=0),4),
            'overlapping_requests':[{'audio':a['request'],'lyrics':l['request']} for a,l in pairs],
            **{k:outcome[k] for k in ['correct_lyrics','audio_before_lyrics','responsive','pass']}})
    maximum=max(r['response_seconds'] for r in run if r['event']=='snapshot')
    passed=len(details)==6 and all(d['overlap_seconds']>0 and d['pass'] and d['audio_before_lyrics'] for d in details)
    return {'status':'PASS' if passed else 'FAIL','run_id':complete[-1],'tracks':details,'maximum_remote_response_seconds':maximum,
        'switch_log':'automation/music-final/events.jsonl','request_log':'test-server/requests.jsonl','notes':'Track switching used explicit PlayNow requests because remote Play creates a one-item queue. PCM-driven playback position and UI loop counters were observed.'}
def queue(capture):
    host=rows(root/'automation/queue-host.jsonl')
    starts=[x for x in host if x['event']=='start']
    if not starts:return {'status':'BLOCKED','reason':'No stress run'}
    start=starts[-1];host=[x for x in host if x.get('run_id')==start['run_id']]
    events=rows(root/'automation'/capture/'events.jsonl')
    receipts=[x for x in host if x['event']=='receipt'];accepted=[x for x in receipts if x['http']==202]
    expected=[]
    for row in accepted:
        cmd=row['command']
        expected.append(('Play',cmd['id']) if cmd['command']=='Play' else ('Seek',int(cmd['seconds']*10000000)))
    if not expected:return {'status':'FAIL','reason':'No accepted commands were recorded'}
    # The stress Play ID is the first dispatch; collect through the last accepted seek.
    dispatches=[x['command'] for x in events if x.get('event')=='dispatch']
    sequence=[];begun=False
    for event in dispatches:
        if event.get('MessageType')=='Play' and event.get('Data',{}).get('ItemIds')==[expected[0][1]]:
            sequence=[];begun=True;sequence.append(('Play',expected[0][1]));continue
        if begun and event.get('MessageType')=='Playstate' and event.get('Data',{}).get('Command')=='Seek':
            sequence.append(('Seek',event['Data']['SeekPositionTicks']))
    limited=[x for x in events if x.get('event')=='poll' and 0<x['room']<x['incoming']]
    pairing_path=root/'automation/phone-pairing.json'
    pairing=json.loads(pairing_path.read_text()) if pairing_path.exists() else {}
    ok=bool(expected) and expected==sequence and bool(limited) and pairing.get('reply')=='works'
    return {'status':'PASS' if ok else 'FAIL','run_id':start['run_id'],'accepted':len(accepted),'dispatched':len(sequence),
        'backpressure_429':sum(x['http']==429 for x in receipts),'accepted_equals_dispatched_in_order':expected==sequence,
        'constrained_polls':limited,'phone_pairing':pairing,
        'expected':expected,'observed':sequence}
if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('check',choices=['music','queue']);p.add_argument('--capture',default='queue-final');a=p.parse_args()
    result=music() if a.check=='music' else queue(a.capture)
    path=root/'automation'/(a.check+'-analysis.json');path.write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps({k:v for k,v in result.items() if k not in ['expected','observed','tracks']}))
