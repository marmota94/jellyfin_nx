"""Prepare the pinned SDL audio driver with lifetime and playback-state fixes."""
from pathlib import Path
import sys

out = Path(sys.argv[1])
tree = out / "SDL2-2.28.5"
patch = (out / "SDL2-2.28.5.patch").read_text()
dynapi = tree / "src/dynapi/SDL_dynapi.h"
text = dynapi.read_text()
if "defined(__SWITCH__)" not in text:
    marker = "#elif defined(DYNAPI_NEEDS_DLOPEN)"
    assert text.count(marker) == 1
    text = text.replace(marker, "#elif defined(__SWITCH__) && __SWITCH__\n#define SDL_DYNAMIC_API 0\n" + marker)
    dynapi.write_text(text)
for name in ("SDL_switchaudio.c", "SDL_switchaudio.h"):
    section = patch.split(f"diff --git a/src/audio/switch/{name} b/src/audio/switch/{name}\n", 1)[1]
    section = section.split("\ndiff --git ", 1)[0]
    text = "\n".join(line[1:] for line in section.splitlines() if line.startswith("+") and not line.startswith("+++")) + "\n"
    if name.endswith(".c"):
        old = "        this->hidden->buffer_tmp = malloc(this->spec.size);\n"
        assert text.count(old) == 1
        text = text.replace(old, "")
        old = "    this->hidden->pool = memalign(0x1000, size);\n"
        assert text.count(old) == 1
        text = text.replace(old, old + """    /* Jellyfin NX: one temporary buffer, owned until CloseDevice. */
    this->hidden->buffer_tmp = malloc(this->spec.size);
    if (!this->hidden->pool || !this->hidden->buffer_tmp) {
        return SDL_OutOfMemory();
    }
""")
        old = "    SDL_free(this->hidden);\n"
        assert text.count(old) == 1
        text = text.replace(old, """    /* Jellyfin NX: the renderer is closed; return its backing pool too. */
    free(this->hidden->pool);
""" + old)
        text = text.replace('#include "SDL_audio.h"', '#include "SDL_audio.h"\n#include "SDL_timer.h"')
        start = text.index("static void\nSWITCHAUDIO_PlayDevice(_THIS)")
        end = text.index("static void\nSWITCHAUDIO_WaitDevice(_THIS)", start)
        text = text[:start] + """static void
SWITCHAUDIO_PlayDevice(_THIS)
{
    int current = -1;
    SDL_bool queued = SDL_FALSE;
    int previous[2] = {-1, -1};
    u32 played = audrvVoiceGetPlayedSampleCount(&this->hidden->driver, 0);
    Uint32 progress_at = SDL_GetTicks();
    const Uint32 period_ms = ((Uint32)this->spec.samples * 1000 + this->spec.freq - 1) / this->spec.freq;
    const Uint32 stall_ms = SDL_max(250u, period_ms * 4 + 50u);

    for (;;) {
        Result res;
        Uint32 now;
        u32 samples;
        if (SDL_AtomicGet(&this->shutdown)) return;
        res = audrvUpdate(&this->hidden->driver);
        if (R_FAILED(res)) {
            SDL_SetError("audrvUpdate failed (0x%x)", res);
            SDL_OpenedAudioDeviceDisconnected(this);
            return;
        }
        if (SDL_AtomicGet(&this->shutdown)) return;

        if (!queued) {
            for (int i = 0; i < 2; ++i) {
                if (this->hidden->buffer[i].state == AudioDriverWaveBufState_Free ||
                    this->hidden->buffer[i].state == AudioDriverWaveBufState_Done) {
                    current = i;
                    break;
                }
            }
            if (current >= 0) {
                Uint8 *ptr = (Uint8 *)this->hidden->pool + current * this->spec.size;
                memcpy(ptr, this->hidden->buffer_tmp, this->spec.size);
                armDCacheFlush(ptr, this->spec.size);
                if (!audrvVoiceAddWaveBuf(&this->hidden->driver, 0, &this->hidden->buffer[current])) {
                    SDL_SetError("audrvVoiceAddWaveBuf failed");
                    SDL_OpenedAudioDeviceDisconnected(this);
                    return;
                }
                if (!audrvVoiceIsPlaying(&this->hidden->driver, 0))
                    audrvVoiceStart(&this->hidden->driver, 0);
                queued = SDL_TRUE;
                progress_at = SDL_GetTicks();
                continue;
            }
        } else if (this->hidden->buffer[current].state == AudioDriverWaveBufState_Playing ||
                   this->hidden->buffer[current].state == AudioDriverWaveBufState_Done) {
            /* The renderer may consume a complete buffer between two updates.
               Do not require observing its transient Playing state. */
            return;
        }

        now = SDL_GetTicks();
        samples = audrvVoiceGetPlayedSampleCount(&this->hidden->driver, 0);
        if (samples != played || previous[0] != this->hidden->buffer[0].state ||
            previous[1] != this->hidden->buffer[1].state) {
            progress_at = now;
            played = samples;
            previous[0] = this->hidden->buffer[0].state;
            previous[1] = this->hidden->buffer[1].state;
        }
        if ((Uint32)(now - progress_at) >= stall_ms) {
            SDL_SetError("Switch audio renderer made no progress");
            SDL_OpenedAudioDeviceDisconnected(this);
            return;
        }
        /* audrenWaitFrame waits forever if the renderer stops signaling.
           Poll at its normal 5 ms cadence so shutdown/timeouts remain bounded.
           When both slots are busy, retain this PCM until one is reusable. */
        SDL_Delay(5);
    }
}

""" + text[end:]
    target = tree / "src/audio/switch" / name
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(text)
# Match the installed archive's private audio-device struct feature layout.
(tree / "include/SDL_config.h").write_bytes(
    Path("/opt/devkitpro/portlibs/switch/include/SDL2/SDL_config.h").read_bytes())
