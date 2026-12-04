#!/usr/bin/env python3
"""Exercise the patched SDL driver's actual open/close bodies with hardware fakes."""
from pathlib import Path
import subprocess
import tempfile
import sys

root = Path(__file__).resolve().parents[1]
source = (root / "build/aurore-switch/sdl-audio-fix/SDL2-2.28.5/src/audio/switch/SDL_switchaudio.c").read_text()


def function(name, result):
    start = source.index(name + "(_THIS")
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return result + " " + source[start:end]


program = r'''
#include <cstdlib>
#include <cassert>
#include <cstring>
#include <cstdio>
static int failAt=-1, attempts, live;
static void* allocate(size_t size) {if(attempts++==failAt)return nullptr;auto p=std::malloc(size);if(p)++live;return p;}
static void release(void* p) {if(p)--live;std::free(p);}
#define malloc allocate
#define free release
#define memalign(a,n) allocate(n)
#define SDL_malloc allocate
#define SDL_free release
#define SDL_zerop(p) std::memset(p,0,sizeof(*(p)))
using u8=unsigned char;using u32=unsigned;using Result=int;
using SDL_AudioFormat=int;using SDL_bool=bool;
constexpr bool SDL_FALSE=false,SDL_TRUE=true;
constexpr int AUDIO_S16SYS=1,AUDREN_FINAL_MIX_ID=0,PcmFormat_Int16=0;
constexpr const char* AUDREN_DEFAULT_DEVICE_NAME="default";
constexpr int arConfig=0;
struct Wave {void* data_raw;unsigned size,start_sample_offset,end_sample_offset;};
struct SDL_PrivateAudioData {bool audr_device,audr_driver;int driver;void* pool;void* buffer_tmp;Wave buffer[2];};
struct Spec {int format=1;unsigned size=16384,samples=4096,channels=2,freq=48000;};
struct Device {SDL_PrivateAudioData* hidden=nullptr;Spec spec;};
#define _THIS Device* self
#define this self
#define R_FAILED(x) ((x)<0)
int SDL_OutOfMemory(){return -1;}
int SDL_SetError(const char*,...){return -1;}
int audrenInitialize(const int*){return 0;}
int audrvCreate(int*,const int*,int){return 0;}
int SDL_FirstAudioFormat(int f){return f;}
int SDL_NextAudioFormat(){return 0;}
void SDL_CalculateAudioSpec(Spec*){}
int audrvMemPoolAdd(int*,void*,unsigned){return 1;}
template<class...T> void audrvMemPoolAttach(T...){}
template<class...T> void audrvDeviceSinkAdd(T...){}
int audrenStartAudioRenderer(){return 0;}
template<class...T> void audrvVoiceInit(T...){}
template<class...T> void audrvVoiceSetDestinationMix(T...){}
template<class...T> void audrvVoiceSetMixFactor(T...){}
template<class...T> void audrvVoiceStart(T...){}
void audrvClose(int*){}
void audrenExit(){}
''' + function("SWITCHAUDIO_OpenDevice", "int") + "\n" + function("SWITCHAUDIO_CloseDevice", "void") + r'''
int main() {
 for(int pass=0;pass<100;++pass) {
  failAt=-1;attempts=0;Device d;assert(SWITCHAUDIO_OpenDevice(&d,nullptr)==0);
  SWITCHAUDIO_CloseDevice(&d);assert(live==0);
 }
 for(int failure=0;failure<3;++failure) {
  failAt=failure;attempts=0;Device d;assert(SWITCHAUDIO_OpenDevice(&d,nullptr)<0);
  if(d.hidden) SWITCHAUDIO_CloseDevice(&d);assert(live==0);
 }
 std::puts("PASS: 100 SDL audio open/close cycles and all 3 allocation-failure points");
}
'''
with tempfile.TemporaryDirectory() as directory:
    cpp, exe = Path(directory) / "audio.cpp", Path(directory) / "audio"
    cpp.write_text(program)
    subprocess.run(["g++", "-std=c++23", "-no-pie", "-fsanitize=address,undefined", "-g", str(cpp), "-o", str(exe)], check=True)
    error_log=Path(directory) / "sanitizer.log"
    with error_log.open("w") as log:
        try:
            subprocess.run([str(exe)], stderr=log, check=True, timeout=20)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            log.flush()
            with error_log.open("rb") as errors:
                errors.seek(max(0,error_log.stat().st_size-8192))
                print(errors.read().decode(errors="replace"),file=sys.stderr)
            raise
