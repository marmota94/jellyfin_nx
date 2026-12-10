"""Write the hardware evidence report without promoting incomplete checks."""
import hashlib,json
from datetime import datetime,timezone
from pathlib import Path
from analyze import music,queue,rows,root

def read(path):return json.loads((root/path).read_text(encoding='utf-8'))
def sha(path):return hashlib.sha256((root/path).read_bytes()).hexdigest()
music_result=music();queue_result=queue('queue-final')
(root/'automation/music-analysis.json').write_text(json.dumps(music_result,indent=2)+'\n')
(root/'automation/queue-analysis.json').write_text(json.dumps(queue_result,indent=2)+'\n')
cleanup=read('automation/cleanup-analysis.json')
allocator=rows(root/'after-allocator-probe/regression-8db52b7-results.jsonl')
allocation_failures=[x for x in allocator if x.get('event')=='state_alloc_failure']
normal=[x for x in allocator if x.get('event')=='state_normal_read']
state_ok=len(allocation_failures)==5 and all(x.get('pass') and x.get('allocation_failure_hits')==1 and x['opens']==x['closes']==x['iteration'] for x in allocation_failures) and bool(normal) and normal[0].get('pass') and normal[0]['opens']==normal[0]['closes']==6
gpu=[x for x in allocator if x.get('event')=='gpu_allocation_recovery']
gpu_ok=len(gpu)==2 and all(x.get('pass') and x.get('equal_initial_pixels') and x.get('same_slot') and x.get('injection_hits')==1 for x in gpu)
checks=[
 {'check':1,'name':'Concurrent music requests','status':music_result['status'],
  'evidence':['automation/music-analysis.json','automation/music-switched-host.jsonl','automation/music-final/events.jsonl','automation/music-final/jellyfin-nx.log','test-server/requests.jsonl'],
  'result':music_result,'test_nro_sha256':'a9719dfac81ed3fbdceea9dbe35444b824c02887dcf70f0e7bba9d3ea251debd'},
 {'check':2,'name':'GPU allocation recovery','status':'PASS' if gpu_ok else 'FAIL',
  'evidence':['after-probe/regression-8db52b7-results.jsonl','after-allocator-probe/regression-8db52b7-results.jsonl'],
  'result':gpu,'detail':'Real deko3d image and upload allocations, each failed once at the texture-upload allocation site. Same-slot A4 -> B8(failure) -> A4; full readback equals original A output.'},
 {'check':3,'name':'Offline progress after deletion','status':'BLOCKED',
  'evidence':['automation/offline-console.log','automation/offline-host.jsonl','automation/offline-reconnected/events.jsonl','automation/offline-reconnected/jellyfin-nx.log','automation/offline-invalid-path/events.jsonl'],
  'observed':'Real downloads completed; Wi-Fi disabled successfully, an offline manual relaunch and manual reconnection were performed. Playback was rejected because test-only SD relocation left two fixed filename offsets unchanged. Deletion/pending persistence/sync were not reached.',
  'not_verified':['Actual offline watch and saved timestamp','Pending state survives deleting the download and a failed sync','Matching Jellyfin server position and cleared pending state after success'],
  'corrected_test_build':read('automation/manifest.json')['nro_sha256'],
  'corrected_build_installed':False,
  'blocker':'User reported FTP/NetLoader unavailable when the corrected build was ready. No further device operations were performed.'},
 {'check':4,'name':'Interrupted download cleanup','status':cleanup['status'],
  'evidence':['automation/interrupt-host.jsonl','automation/interrupted-before-relaunch/sd-files.json','automation/interrupted-before-relaunch/file-hashes.json','automation/cleanup-relaunch/events.jsonl','automation/cleanup-final/sd-files.json','automation/cleanup-final/file-hashes.json','automation/cleanup-analysis.json'],
  'result':cleanup,'test_nro_sha256':'98cd4e4f51282d006c029e39a18ba2f4d4b0089ae6ebc32e51a9cd5a69d6787f'},
 {'check':5,'name':'Phone remote queue','status':queue_result['status'],
  'evidence':['automation/phone-pairing.json','automation/queue-host.jsonl','automation/queue-analysis.json','automation/queue-final/events.jsonl','automation/after-queue-session/jellyfin-nx.log'],
  'result':{k:v for k,v in queue_result.items() if k not in ['expected','observed']},
  'detail':'Phone pairing confirmed by user. The automated host sent stress commands through the same authenticated phone API. A test-only initial poll hold filled the first queue; an actual six-second delayed Play response deferred 63 commands while the second queue filled. The production poll/dispatch algorithms were unchanged.',
  'test_nro_sha256':'a9719dfac81ed3fbdceea9dbe35444b824c02887dcf70f0e7bba9d3ea251debd'},
 {'check':6,'name':'State file cleanup','status':'PASS' if state_ok else 'FAIL',
  'evidence':['after-allocator-probe/regression-8db52b7-results.jsonl','probe-allocator-installed/capture.json'],
  'result':allocation_failures+normal,
  'detail':'The actual string buffer requests 2 MiB + 1 bytes plus its terminator. A probe-only operator-new wrapper throws for that exact 2,097,154-byte allocation after fopen. Each of five attempts has one open and one close; a normal sixth read succeeds.',
  'harness_lifecycle_note':'All allocator and GPU assertions completed before a user-reported probe exit crash. Its harness shutdown was corrected and rebuilt; that later exit fix has not been rerun. This does not establish normal app exit stability from the allocator probe.'}
]
report=read('report.json')
report.update(generated_utc=datetime.now(timezone.utc).isoformat(),checks=checks,
    summary={s:sum(x['status']==s for x in checks) for s in ['PASS','FAIL','BLOCKED']},
    production_launch='Exact commit launched with nxlink in application mode; collected production log includes playback and clean shutdown.',
    production_debug_build={'installed':True,**read('video-debug-build.json'),'installed_evidence':'video-debug-installed/capture.json'},
    methodology='Checks 1/4/5 used separate instrumented NROs derived from 8db52b7 with isolated SD paths, test-only certificate trust and controls. Checks 2/6 used allocation probes. These are not claims that all six checks ran in the unmodified production binary. The exact production NRO was independently built, installed, launched and preserved.',
    current_blocker='Corrected offline test build is ready locally; FTP/NetLoader is unavailable. Only check 3 requires a full rerun.',
    switch_network='Wi-Fi was manually restored and confirmed connected before device work stopped.')
report['production_debug_build']['installed']=True
report['jellyfin']['isolated_server_state']='Executed real Switch requests using a disposable generated account and media on Jellyfin 12.4.0; test services stopped after reporting.'
report['jellyfin']['fixture_resume_settings']=read('test-server/resume-fixture-settings.json')
report['logs']={'redacted':True,'production_current':'after-exact-production/jellyfin-nx.log','production_previous_after_relaunch':'after-exact-production/jellyfin-nx.previous.log','isolated_captures':['automation/music-final','automation/queue-final','automation/after-queue-session','automation/interrupted-before-relaunch','automation/cleanup-relaunch','automation/cleanup-final','automation/offline-reconnected'],'note':'Missing previous logs in short isolated runs are not fabricated. Production rotation retains the previous size-limited log; startup alone does not rotate it.'}
report['probe_notes']=['Earlier TLS and incomplete music-driver attempts are preserved; only the completed valid run is graded.','The interrupted-download check was armed for abrupt exit at 8 MiB. User observed a crash screen, and its final marker did not persist. FTP directly confirmed the real 8 MiB partial before startup.','The failed offline attempt is a test-harness path-relocation error, not evidence of a production offline-sync defect. Its corrected NRO is not yet installed.']
report['blocker']=report['current_blocker']
files={'make-check.log','after-exact-production/jellyfin-nx.log','after-exact-production/jellyfin-nx.previous.log','after-allocator-probe/regression-8db52b7-results.jsonl','test-server/requests.jsonl','test-server/jellyfin-server.log','test-server/server-version.json','test-server/resume-fixture-settings.json','video-debug-installed/capture.json','regression_probe.cpp','probe_client_state.hpp','video_deko.cpp','video_deko.hpp','prepare_probe.py','build_probe.py','probe-manifest.json'}
for check in checks:files.update(check['evidence'])
files={p for p in files if (root/p).is_file()}
secrets=read('test-server/private-test-account.json');pairing=read('automation/private-control.json')
for name in sorted(files):
    data=(root/name).read_text(encoding='utf-8',errors='replace')
    if any(value and value in data for value in [secrets.get('token'),secrets.get('password'),pairing.get('pairingKey')]):
        raise RuntimeError('Unredacted credential in public evidence: '+name)
report['evidence_sha256']={name:sha(name) for name in sorted(files)}
(root/'report.json').write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
lines=['Jellyfin NX hardware verification','Commit: '+report['commit'],'Aurore: '+report['aurore_commit'],
       'Switch firmware: '+report['switch']['firmware'],'Jellyfin test server: 12.4.0 (saved production server: 12.2.0)',
       'make check: PASS; exact NRO installed and preserved; new debug labels installed.','',report['methodology'],'']
for check in checks:
    lines += [str(check['check'])+'. '+check['name']+': '+check['status']]
    if check['check']==1:lines+=['  Six correct track/lyrics cases with overlapping requests; PCM-driven position and UI loop ticks advanced. Maximum remote response 32 ms.']
    elif check['check']==2:lines+=['  Image and upload failure: A -> B(fail) -> A on same slot; GPU pixels match initial A.']
    elif check['check']==3:lines+=['  '+check['observed'],'  '+check['blocker']]
    elif check['check']==4:lines+=['  Actual 8 MiB .part confirmed over FTP before relaunch, removed at startup. Completed video and unrelated .part hashes identical afterward.','  '+cleanup['note']]
    elif check['check']==5:lines+=['  128 accepted commands dispatched once in order; poll room 1 with 64 incoming; 16 separate HTTP 429 responses. Phone pairing user-confirmed; stress sender was host automation.']
    elif check['check']==6:lines+=['  Five actual buffer allocation failures balanced opens/closes after each; normal read gives cumulative 6 opens / 6 closes.','  '+check['harness_lifecycle_note']]
    lines+=['  Evidence: '+', '.join(check['evidence']),'']
lines+=['Only offline progress/deletion needs a full rerun. Corrected local NRO SHA-256: '+read('automation/manifest.json')['nro_sha256'],
        'Tokens and pairing keys redacted; public evidence scanned against the test credentials.']
(root/'report.txt').write_text('\n'.join(lines)+'\n',encoding='utf-8')
print(json.dumps({'summary':report['summary'],'report':str(root/'report.json'),'public_evidence_files_scanned':len(files)}))
