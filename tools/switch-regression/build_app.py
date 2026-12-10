"""Build a separate instrumented NRO; never edit production sources or NRO."""
from pathlib import Path
import concurrent.futures,hashlib,json,re,shlex,shutil,subprocess
repo=Path(__file__).resolve().parents[2]
tools=Path(__file__).resolve().parent
base='8db52b758a44a4b56b4d493391adb801f390bf21'
def original(path):
    return subprocess.check_output(['git','show',base+':'+str(path)],cwd=repo).decode('utf-8')
work=repo/'build/hardware-tests/8db52b7-verification/automation'
work.mkdir(exist_ok=True)
sources=['main','local_remote','jellyfin','download','music_player','video_player','update','diagnostics','video_deko']
for source in (repo/'source').glob('*.hpp'):
    (work/source.name).write_text(original('source/'+source.name).replace('sdmc:/switch/jellyfin_nx','sdmc:/switch/jellyfin_nx/regression-app'))
shutil.copyfile(repo/'source/mpv_deko_bridge.h',work/'mpv_deko_bridge.h')
shutil.copyfile(tools/'regression_hooks.hpp',work/'regression_hooks.hpp')
methods=(tools/'app_methods.inc').read_text()
for name in sources:
    text=original('source/'+name+'.cpp').replace('sdmc:/switch/jellyfin_nx','sdmc:/switch/jellyfin_nx/regression-app')
    if name in ['main','local_remote','jellyfin','download','video_player']:text='#include "regression_hooks.hpp"\n'+text
    if name in ['jellyfin','download','video_player']:
        text=re.sub(r'(curl_easy_setopt\((\w+)(?:\.get\(\))?, CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem"\);)',
            lambda m:m[1]+'\n    curl_easy_setopt('+m[2]+('.get()' if '.get()' in m[1] else '')+', CURLOPT_SSL_CTX_FUNCTION, regressionTlsContext);',text)
        assert 'CURLOPT_SSL_CTX_FUNCTION' in text, name
    if name=='video_player':
        # Preserve the original one-component filename whitelist after the
        # test-only directory relocation. Production's prefix length is 35.
        prefix='sdmc:/switch/jellyfin_nx/regression-app/downloads/'
        text=text.replace('url.substr(35)',f'url.substr({len(prefix)})')
        text=text.replace("url.find_last_of('/') == 34",f"url.find_last_of('/') == {len(prefix)-1}")
    if name=='main':
        text=text.replace('private:\n    Box* body;',methods+'\nprivate:\n    Box* body;',1)
        text=text.replace('std::make_unique<jellyfin::LocalRemote>(session, makeDeviceId())','std::make_unique<jellyfin::LocalRemote>(session, regressionPairKey())')
        text=text.replace('        // render() replaces the player','        remote->setStatus(regressionSnapshot());\n        if(std::chrono::steady_clock::now()<regressionPollHold)return;\n        // render() replaces the player',1)
        text=text.replace('            try {\n                const auto type = event.value',
            '            regressionTrace({{"event","dispatch"},{"command",event}});\n'
            '            if(event.value("MessageType","")=="NXTest") {regressionAction(event.at("Data"));continue;}\n'
            '            try {\n                const auto type = event.value',1)
        text=text.replace('    try { jellyfin::cleanPartialDownloads(); }',
            '    regressionTrace({{"event","startup_before_cleanup"},{"files",regressionFiles()},{"applet_type",int(appletGetAppletType())},{"network",regressionNetwork()}});\n'
            '    try { jellyfin::cleanPartialDownloads(); }',1)
        text=text.replace('    const auto curlStatus = curl_global_init',
            '    regressionTrace({{"event","startup_after_cleanup"},{"files",regressionFiles()}});\n    const auto curlStatus = curl_global_init',1)
        text=text.replace('        app.tick();','        { app.tick(); app.regressionTick(); }',1)
        assert 'void regressionTick()' in text and '"event","dispatch"' in text
    if name=='local_remote':
        text=text.replace('        } else if (method == "GET" && path == "/api/browse") {',
            '        } else if (method == "GET" && path == "/api/test-log") {\n'
            '            respond(fd,200,Json{{"events",regressionTail("events.jsonl")},{"app",regressionTail("jellyfin-nx.log")}}.dump());\n'
            '        } else if (method == "GET" && path == "/api/browse") {',1)
        text=text.replace('        if (name == "Play") {','        if(name=="Test") {event={{"MessageType","NXTest"},{"Data",value}};}\n        else if (name == "Play") {',1)
        text=text.replace('    const auto count = std::min(limit, impl->pending.size());',
            '    const auto count = std::min(limit, impl->pending.size());\n'
            '    if(!impl->pending.empty())regressionTrace({{"event","poll"},{"incoming",impl->pending.size()},{"room",limit},{"returned",count}});',1)
    (work/(name+'.cpp')).write_text(text)
build=repo/'build/aurore-switch'
flags=(build/'CMakeFiles/jellyfin_nx.dir/flags.make').read_text()
args=[]
for name in ['CXX_DEFINES','CXX_INCLUDES','CXX_FLAGS']:args+=shlex.split(re.search('^'+name+r' = (.*)$',flags,re.M)[1])
args=['-I'+str(work),'-DCLIENT_STATE_ROOT="sdmc:/switch/jellyfin_nx/regression-app"']+args
compiler='/opt/devkitpro/devkitA64/bin/aarch64-none-elf-g++'
def compile(name):
    subprocess.run([compiler,*args,'-c',str(work/(name+'.cpp')),'-o',str(work/(name+'.o'))],check=True)
with concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:list(pool.map(compile,sources))
wrapper=repo/'vendor/aurore/library/lib/platforms/switch/switch_wrapper.c'
(work/'switch_wrapper.c').write_text(wrapper.read_text().replace('nifmInitialize(NifmServiceType_User)','nifmInitialize(NifmServiceType_Admin)'))
cargs=[]
for name in ['C_DEFINES','C_INCLUDES','C_FLAGS']:cargs+=shlex.split(re.search('^'+name+r' = (.*)$',flags,re.M)[1])
subprocess.run(['/opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc',*cargs,'-c',str(work/'switch_wrapper.c'),'-o',str(work/'switch_wrapper.o')],check=True)
link=shlex.split((build/'CMakeFiles/jellyfin_nx.dir/link.txt').read_text())
link=[str(work/'switch_wrapper.o') if x=='CMakeFiles/jellyfin_nx.dir/vendor/aurore/library/lib/platforms/switch/switch_wrapper.o' else x for x in link]
for name in sources:
    link=[str(work/(name+'.o')) if x=='CMakeFiles/jellyfin_nx.dir/source/'+name+'.o' else x for x in link]
link=[str(work/'regression_app.elf') if x=='jellyfin_nx.elf' else x for x in link]
subprocess.run(link,cwd=build,check=True)
resources=work/'resources'
shutil.copytree(build/'resources',resources,dirs_exist_ok=True)
for locale in ['en-US','es-419']:
    (resources/'i18n'/locale/'video.json').write_text(original('resources/i18n/'+locale+'/video.json'))
with (resources/'letsencrypt-roots.pem').open('ab') as output:
    output.write(b'\n'+(work.parent/'test-server/ca.crt').read_bytes())
shutil.copyfile(work.parent/'test-server/ca.der',resources/'regression-ca.der')
subprocess.run(['/opt/devkitpro/tools/bin/nacptool','--create','Jellyfin NX Controlled Test','Jellyfin NX','0.1.0',str(work/'app.nacp')],check=True)
subprocess.run(['/opt/devkitpro/tools/bin/elf2nro',str(work/'regression_app.elf'),str(work/'jellyfin_regression_app.nro'),
    '--nacp='+str(work/'app.nacp'),'--romfsdir='+str(resources)],check=True)
manifest={'base_commit':base,
    'changes':['Isolated SD paths, including rebased fixed download-path offsets preserving the filename whitelist','Additional test CA imported into native TLS context; verification remains enabled','Authenticated test commands and scheduled actions','Read-only queue/heartbeat/startup logging and live log retrieval','Test-only copy of the pinned Switch wrapper opens nifm:a for physical Wi-Fi control'],
    'files':{str(p.relative_to(work)):hashlib.sha256(p.read_bytes()).hexdigest() for p in work.glob('*.cpp')},
    'nro_sha256':hashlib.sha256((work/'jellyfin_regression_app.nro').read_bytes()).hexdigest()}
(work/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print('Separate controlled test NRO built; production sources and NRO unchanged.')
