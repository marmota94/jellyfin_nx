import json,time
import control
out=control.work/'automation/music-switched-host.jsonl'
run_id=time.time_ns()
media=json.loads((control.work/'automation/media.json').read_text())
tracks=sorted([x for x in media if x['type']=='Audio'],key=lambda x:x['name'])
assert len(tracks)>=3
control.mode(lyrics_delay=3)
previous_ticks=None
def record(row):
    row['run_id']=run_id
    row['host_monotonic']=time.monotonic()
    with out.open('a') as f:f.write(json.dumps(row)+'\n')
    print(json.dumps(row),flush=True)
record({'event':'start','track_switch_method':'PlayNow; remote Play creates a one-item queue'})
for number,index in enumerate([0,1,2,1,2,1],1):
    previous_ticks=None
    command='Play'
    body={'command':command,'id':tracks[index]['id']}
    status,_=control.remote(body);assert status==202
    expected=tracks[index];record({'event':'command','iteration':number,'command':command,'expected_item':expected['id']})
    deadline=time.monotonic()+12;correct=False;saw_early_audio=False;responsive=True
    while time.monotonic()<deadline:
        start=time.monotonic();code,snapshot=control.remote();duration=time.monotonic()-start
        responsive=responsive and code==200 and duration<2
        if snapshot.get('music_item')==expected['id']:
            if snapshot.get('position',0)>.1 and not snapshot.get('lyric'):saw_early_audio=True
            correct=('UNIQUE LYRICS TRACK '+str(index+1)) in snapshot.get('lyric','')
        ticks=snapshot.get('loop_ticks',0)
        if previous_ticks is not None:responsive=responsive and ticks>previous_ticks
        previous_ticks=ticks
        record({'event':'snapshot','iteration':number,'response_seconds':round(duration,4),'status':snapshot})
        if correct and snapshot.get('position',0)>2:break
        time.sleep(.5)
    record({'event':'track_result','iteration':number,'correct_lyrics':correct,'audio_before_lyrics':saw_early_audio,'responsive':responsive,'pass':correct and responsive})
    assert correct and responsive,'Music hardware check failed; see snapshots'
control.remote({'command':'Stop'})
control.mode()
record({'event':'complete','pass':True})
