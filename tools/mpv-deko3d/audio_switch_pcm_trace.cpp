// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostic-only observation of the unchanged mpv SDL audio callback.
#include <SDL2/SDL.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {
SDL_AudioCallback original;
void* originalUser;
SDL_AudioFormat format;
std::atomic<std::uint64_t> callbacks{}, nonzero{};
void observe(void*, Uint8* stream, int bytes)
{
    original(originalUser,stream,bytes);
    bool signal=false;
    if(format==AUDIO_S16SYS) {
        // A sparse read measures signal presence without changing samples.
        for(int offset=0;offset+2<=bytes;offset+=32) {
            std::int16_t sample;
            std::memcpy(&sample,stream+offset,sizeof(sample));
            if(sample>2 || sample<-2) {signal=true;break;}
        }
    }
    if(signal) nonzero.fetch_add(1,std::memory_order_relaxed);
    callbacks.fetch_add(1,std::memory_order_relaxed);
}
}
extern "C" int __real_SDL_OpenAudio(SDL_AudioSpec*,SDL_AudioSpec*);
extern "C" int __wrap_SDL_OpenAudio(SDL_AudioSpec* desired,SDL_AudioSpec* obtained)
{
    if(!desired || !desired->callback) return __real_SDL_OpenAudio(desired,obtained);
    auto observed=*desired;
    original=desired->callback;originalUser=desired->userdata;format=desired->format;
    observed.callback=observe;observed.userdata=nullptr;
    return __real_SDL_OpenAudio(&observed,obtained);
}
extern "C" std::uint64_t jf_audio_pcm_callbacks() {return callbacks.load(std::memory_order_relaxed);}
extern "C" std::uint64_t jf_audio_pcm_nonzero() {return nonzero.load(std::memory_order_relaxed);}
