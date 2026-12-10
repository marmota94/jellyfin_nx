"""Authenticated host driver for the isolated Switch regression app."""
import argparse,ftplib,hashlib,io,json,secrets,ssl,time
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request,build_opener,ProxyHandler,HTTPSHandler

repo=Path(__file__).resolve().parents[2]
work=repo/'build/hardware-tests/8db52b7-verification'
server=work/'test-server'
private=server/'private-test-account.json'
cfg=json.loads(private.read_text())
keyfile=work/'automation/private-control.json'
if not keyfile.exists():keyfile.write_text(json.dumps({'pairingKey':secrets.token_hex(16)}))
key=json.loads(keyfile.read_text())['pairingKey']
opener=build_opener(ProxyHandler({}),HTTPSHandler(context=ssl.create_default_context(cafile=str(server/('ca.crt' if (server/'ca.crt').exists() else 'localhost.crt')))))
def api(path,data=None):
    headers={'Authorization':'MediaBrowser Client="NX Test", Device="Test Host", DeviceId="nx-regression-host", Version="1", Token="'+cfg['token']+'"','Content-Type':'application/json'}
    with opener.open(Request('https://192.168.1.124:8443'+path,headers=headers,data=None if data is None else json.dumps(data).encode()),timeout=30) as response:
        b=response.read();return json.loads(b) if b else None
def ftp():
    f=ftplib.FTP();f.connect('192.168.1.107',5000,timeout=10);f.login();return f
def remote(data=None,path=None):
    req=Request('http://192.168.1.107:8080/api/'+(path or ('status' if data is None else 'command')),
        headers={'Authorization':'Bearer '+key,'Content-Type':'application/json'},data=None if data is None else json.dumps(data).encode())
    try:
        with opener.open(req,timeout=10) as r:return r.status,json.loads(r.read())
    except HTTPError as e:return e.code,{}
def mode(**values):
    (server/'mode.json').write_text(json.dumps(values))
def stage():
    data=api('/Items?Recursive=true&IncludeItemTypes=Audio,Video,Movie&Fields=Path&UserId='+cfg['userId'])
    media=[{'id':x['Id'],'name':x['Name'],'type':x['Type'],'duration':x.get('RunTimeTicks',0)/1e7} for x in data['Items']]
    (work/'automation/media.json').write_text(json.dumps(media,indent=2))
    f=ftp();base='/switch/jellyfin_nx/regression-app'
    try:f.mkd(base)
    except ftplib.all_errors:pass
    login={k:cfg[k] for k in ['deviceId','userId','token','username']};login['server']='https://192.168.1.124:8443'
    f.storbinary('STOR '+base+'/session.json',io.BytesIO(json.dumps(login).encode()))
    f.storbinary('STOR '+base+'/preferences.json',io.BytesIO(json.dumps({'remoteControl':True,'automaticUpdates':False,'language':'en'}).encode()))
    f.storbinary('STOR '+base+'/private-control.json',io.BytesIO(keyfile.read_bytes()))
    nro=(work/'automation/jellyfin_regression_app.nro').read_bytes()
    target='/switch/jellyfin_nx/jellyfin_regression_app.nro'
    artifacts=work/'automation/artifacts';artifacts.mkdir(exist_ok=True)
    old=io.BytesIO()
    try:
        f.retrbinary('RETR '+target,old.write)
        old_data=old.getvalue();old_sha=hashlib.sha256(old_data).hexdigest()
        (artifacts/(old_sha+'.nro')).write_bytes(old_data)
    except ftplib.error_perm:pass
    sha=hashlib.sha256(nro).hexdigest();(artifacts/(sha+'.nro')).write_bytes(nro)
    (artifacts/(sha+'.json')).write_bytes((work/'automation/manifest.json').read_bytes())
    f.storbinary('STOR '+target,io.BytesIO(nro))
    b=io.BytesIO();f.retrbinary('RETR '+target,b.write);assert b.getvalue()==nro
    f.quit();print(json.dumps({'nro_sha256':hashlib.sha256(nro).hexdigest(),'media':media}))
def capture(label):
    f=ftp();out=work/'automation'/label;out.mkdir(exist_ok=True)
    for name in ['events.jsonl','jellyfin-nx.log','jellyfin-nx.previous.log','client-state.json']:
        b=io.BytesIO()
        try:f.retrbinary('RETR /switch/jellyfin_nx/regression-app/'+name,b.write)
        except ftplib.error_perm:continue
        s=b.getvalue().decode('utf-8',errors='replace').replace(cfg['token'],'[REDACTED]').replace(key,'[REDACTED]')
        (out/name).write_text(s,encoding='utf-8')
    try:
        listing=list(f.mlsd('/switch/jellyfin_nx/regression-app/downloads'))
        (out/'sd-files.json').write_text(json.dumps(listing,indent=2))
        hashes={}
        for name,facts in listing:
            if facts.get('type')=='file' and (name.startswith('NX Completed Guard [') or name=='unrelated-user-file.part'):
                digest=hashlib.sha256()
                f.retrbinary('RETR /switch/jellyfin_nx/regression-app/downloads/'+name,digest.update)
                hashes[name]={'bytes':int(facts['size']),'sha256':digest.hexdigest()}
        (out/'file-hashes.json').write_text(json.dumps(hashes,indent=2)+'\n')
    except ftplib.all_errors:pass
    f.quit();print('Captured redacted evidence: '+str(out))
def live(label):
    status,data=remote(path='test-log');assert status==200
    out=work/'automation'/label;out.mkdir(exist_ok=True)
    for kind,name in [('events','events.jsonl'),('app','jellyfin-nx.log')]:
        (out/name).write_text(data[kind].replace(cfg['token'],'[REDACTED]').replace(key,'[REDACTED]'),encoding='utf-8')
    print('Captured live logs: '+str(out))

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('action',choices=['stage','status','command','mode','capture','live']);p.add_argument('value',nargs='?',default='{}');a=p.parse_args()
    if a.action=='stage':stage()
    elif a.action=='status':print(json.dumps(remote()))
    elif a.action=='command':print(json.dumps(remote(json.loads(a.value))))
    elif a.action=='mode':mode(**json.loads(a.value));print('Fixture mode updated')
    elif a.action=='capture':capture(a.value)
    elif a.action=='live':live(a.value)
