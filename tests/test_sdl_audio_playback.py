#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise prepared Switch SDL PlayDevice state transitions with host fakes.

Each case runs under ASan/UBSan in its own bounded subprocess. It does not
modify the existing generated driver, SDK, or Switch hardware. By default the
real preparation script generates a fresh driver in a temporary directory.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "build/aurore-switch/sdl-audio-fix/SDL2-2.28.5/src/audio/switch/SDL_switchaudio.c"


def function(source, name):
    start = source.index(name + "(_THIS")
    opening = source.index("{", start)
    end, depth = opening + 1, 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return "void " + source[start:end]


PREFIX = r'''
#include <cassert>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
using Uint8=unsigned char;using Uint32=unsigned;using u32=unsigned;using Result=int;
using SDL_bool=bool;constexpr bool SDL_FALSE=false,SDL_TRUE=true;
enum WaveState {AudioDriverWaveBufState_Free,AudioDriverWaveBufState_Waiting,
 AudioDriverWaveBufState_Queued,AudioDriverWaveBufState_Playing,AudioDriverWaveBufState_Done};
struct Wave {WaveState state=AudioDriverWaveBufState_Free;};
struct Hidden {int driver=0;Wave buffer[2];void* buffer_tmp;Uint8* pool;};
struct Device {Hidden* hidden;struct Spec{int size=16,samples=4096,freq=48000;} spec;int shutdown=0;};
#define _THIS Device* self
#define this self
#define SDL_AtomicGet(p) (*(p))
#define SDL_max(a,b) std::max(a,b)
#define R_FAILED(r) ((r)<0)
std::string scenario;
Device* device;
Wave* submitted=nullptr;
int updates=0,waits=0,starts=0,adds=0,disconnected=0;
Uint32 ticks=0;
Uint32 SDL_GetTicks(){return ticks;}
void SDL_OpenedAudioDeviceDisconnected(Device*){++disconnected;}
int SDL_SetError(const char*,...){return -1;}
u32 audrvVoiceGetPlayedSampleCount(int*,int){return 0;}
void snapshot(const char* step){
 std::printf("%s updates=%d waits=%d states=%d,%d shutdown=%d starts=%d\n",step,updates,waits,
  int(device->hidden->buffer[0].state),int(device->hidden->buffer[1].state),device->shutdown,starts);
 std::fflush(stdout);
}
void armDCacheFlush(void*,int){}
bool audrvVoiceAddWaveBuf(int*,int,Wave* wave){
 ++adds;
 submitted=wave;
 if(scenario=="add-failure")return false;
 wave->state=AudioDriverWaveBufState_Queued;return true;
}
bool audrvVoiceIsPlaying(int*,int){return true;}
void audrvVoiceStart(int*,int){++starts;}
int audrvUpdate(int*){
 ++updates;
 if(scenario=="update-error")return -123;
 if(scenario=="both-busy"&&!submitted&&updates>=3)device->hidden->buffer[0].state=AudioDriverWaveBufState_Done;
 if(submitted&&(scenario=="normal"||scenario=="both-busy"))submitted->state=AudioDriverWaveBufState_Playing;
 if(submitted&&scenario=="skipped-playing")submitted->state=AudioDriverWaveBufState_Done;
 return 0;
}
void SDL_Delay(Uint32 milliseconds){
 ticks+=milliseconds;
 ++waits;
 if((scenario=="shutdown"||scenario=="busy-shutdown")&&waits>=2)device->shutdown=1;
 if(waits==1||waits==2)snapshot("waiting");
}
void audrenWaitFrame(){SDL_Delay(5);}
'''

SUFFIX = r'''
int main(int argc,char** argv){
 assert(argc==2);scenario=argv[1];
 Uint8 pool[32]{},temporary[16];std::memset(temporary,0x5a,sizeof(temporary));
 Hidden hidden;hidden.pool=pool;hidden.buffer_tmp=temporary;
 Device audio{&hidden};device=&audio;
 if(scenario=="no-playing-buffer"||scenario=="both-busy"||scenario=="busy-shutdown"||scenario=="tick-wrap"){
  hidden.buffer[0].state=AudioDriverWaveBufState_Queued;
  hidden.buffer[1].state=AudioDriverWaveBufState_Queued;
 }
 if(scenario=="tick-wrap")ticks=0xfffffff0u;
 snapshot("enter");SWITCHAUDIO_PlayDevice(&audio);snapshot("returned");
 if(scenario=="normal"||scenario=="skipped-playing"||scenario=="both-busy"){
  assert(disconnected==0&&adds==1&&submitted);
  assert(std::memcmp(pool,temporary,sizeof(temporary))==0);
  if(scenario=="both-busy")assert(waits>=2); // original PCM was retained while both slots were busy
 }else if(scenario=="shutdown"||scenario=="busy-shutdown"){
  assert(device->shutdown&&disconnected==0);
  assert(adds==(scenario=="shutdown"?1:0));
 }else{
  assert(disconnected==1);
  if(scenario=="update-error")assert(adds==0);
  if(scenario=="add-failure")assert(adds==1);
  if(scenario=="no-playing-buffer"||scenario=="tick-wrap")assert(adds==0&&waits>0);
 }
}
'''


def text(value):
    return value.decode(errors="replace") if isinstance(value, bytes) else (value or "")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", type=Path, help="Use an existing driver instead of preparing a fresh temporary copy")
    parser.add_argument("--timeout", type=float, default=1.0)
    args = parser.parse_args()
    issues = 0
    with tempfile.TemporaryDirectory(prefix="jellyfin-sdl-playback-") as directory:
        work = Path(directory)
        driver = args.driver
        if driver is None:
            prepared = work / "prepared"
            tree = prepared / "SDL2-2.28.5"
            (tree / "src/dynapi").mkdir(parents=True)
            (tree / "include").mkdir()
            shutil.copyfile(DRIVER.parents[4] / "SDL2-2.28.5.patch", prepared / "SDL2-2.28.5.patch")
            shutil.copyfile(DRIVER.parents[3] / "src/dynapi/SDL_dynapi.h", tree / "src/dynapi/SDL_dynapi.h")
            subprocess.run([sys.executable, str(ROOT / "tools/mpv-deko3d/sdl_audio_prepare.py"), str(prepared)], check=True)
            driver = tree / "src/audio/switch/SDL_switchaudio.c"
        source = driver.read_text(encoding="utf-8")
        program, binary = work / "probe.cpp", work / "probe"
        program.write_text(PREFIX + function(source, "SWITCHAUDIO_PlayDevice") + SUFFIX, encoding="utf-8")
        subprocess.run([os.environ.get("CXX", "g++"), "-std=c++23", "-no-pie", "-g",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        str(program), "-o", str(binary)], check=True)
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        for case in ("normal", "skipped-playing", "shutdown", "update-error", "add-failure", "no-playing-buffer",
                     "both-busy", "busy-shutdown", "tick-wrap"):
            row = {"case": case}
            try:
                result = subprocess.run([str(binary), case], capture_output=True, text=True,
                                        timeout=args.timeout, env=env)
                row.update(outcome="returned" if result.returncode == 0 else "sanitizer_or_process_failure",
                           returncode=result.returncode, stdout=result.stdout[-2048:], stderr=result.stderr[-4096:])
                safe = result.returncode == 0
            except subprocess.TimeoutExpired as error:
                row.update(outcome="hang", timeout_seconds=args.timeout,
                           stdout=text(error.stdout)[-2048:], stderr=text(error.stderr)[-4096:])
                safe = False
            row["pass"] = safe
            print(json.dumps(row), flush=True)
            if case == "normal" and not safe:
                raise RuntimeError("Normal transition control failed; diagnostic baseline is invalid")
            issues += not safe
    print(json.dumps({"event": "complete", "unsafe_cases": issues, "pass": issues == 0}), flush=True)
    return 1 if issues else 0


if __name__ == "__main__":
    raise SystemExit(main())
