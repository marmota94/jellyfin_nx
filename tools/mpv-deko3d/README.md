# deko3d video backend

The Switch player keeps mpv's timing, audio, stream callbacks, seeking and
subtitle engine. A small render-backend overlay supplies decoded YUV planes and
libass/BGRA subtitle bitmaps to `source/video_deko.cpp`. deko3d shaders convert
YUV to RGB, scale/crop/rotate the picture and blend subtitles into a GPU texture
matching the physical framebuffer, up to 1920x1080. NanoVG samples that texture
directly; there is no per-frame CPU RGB
surface or RGB texture upload. The desktop software renderer remains available.

NVTEGRA now uses **zero-copy input sharing**: the backend registers an NVTEGRA
device with mpv, requests `nvtegra`, and maps the decoder's existing allocation
with deko3d `MemBlockMaker::setStorage`. NV12/P010 planes are sampled directly as
two-GOB block-linear images using their decoded strides and allocation offsets.
No frame download, CPU plane copy or GPU texture upload occurs on that path.
Software decoding retains the YUV upload path, also used by the copy-back probe
control. YUV conversion still writes an RGB output texture for UI composition.

FFmpeg's NVTEGRA decoder waits for decode completion in its frame post-process
callback before returning a frame. The renderer retains a decoder-frame reference
until its video-read fence completes. A bounded cache of 32 mappings retains
allocation and hardware-context references; in-flight frames also retain cache
entries if evicted. Imported CPU cacheability matches FFmpeg's allocation. Each
plane validates dimensions, strides, offsets, alignment and allocation bounds.
The installed toolchain remains untouched. Hardware acceptance of this new path
is recorded separately below; the older runs describe the copy-back revision.
The renderer handles planar YUV420P/YUV420P10, NV12/P010, limited/full range,
BT.601/709/2020 YUV matrices, chroma sample locations, negative pitches and
right-angle rotation. PQ/HLG video uses static HDR-to-SDR tone mapping with
linear gamut conversion and highlight rolloff; dynamic HDR10+ and Dolby Vision
metadata are not interpreted.
Three frame slots own separate output images, descriptors, command memory,
uniforms and upload textures. The CPU waits only when reusing an unfinished slot.
The video queue waits on the slot's last UI-consumption fence before writing its
output; the UI queue waits on video completion before sampling it. A post-frame
callback signals UI consumption after presentation submission, including redraws
while paused. Whole-queue waits are reserved for teardown/error recovery. An
immutable cache-invalidation command list and all slot resources are reused.
Separate planar, NV12/P010, libass A8 and BGRA fragment shaders avoid sampling
unused planes. GPU pixel tests remain mandatory for shader changes.

## Build

Use the same Switch toolchain as the app. CMake builds the backend overlay and
compiles the shaders with `uam`. The overlay replaces only the software render
backend object in a **build-local copy** of libmpv; it preserves the original
software implementation and adds the `deko3d` API. The installed toolchain is
not modified.

The verified toolchain image is
`devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282`.

`build.sh` checks both the exact installed archive hash and the downloaded mpv
0.39.0 source hash. Private backend structures are intentionally tied to this
version. A different archive fails the build rather than assuming ABI
compatibility. The generated config selects the POSIX threading layout used by
that archive. Updating the toolchain requires auditing the overlay against its
matching source and recording a new archive hash.

The Aurore extension is a generated header overlay adding a wrapper for a
caller-owned GPU texture. All Aurore and application translation units see that
same header. The submodule checkout is not edited; playback owns the GPU memory
and NanoVG wrappers, drains both queues at teardown, and removes the wrappers
before releasing their images.

## Hardware probe

Generate the media first with `tools/switch-playback-bench/prepare.sh`, then:

```sh
cmake -S . -B build/aurore-switch -DAURORE_PLATFORM=SWITCH \
  -DAURORE_GRAPHICS=DEKO3D -DCMAKE_BUILD_TYPE=Release \
  -DJELLYFIN_NX_BUILD_DEKO_PROBE=ON
cmake --build build/aurore-switch --parallel "$(nproc)"
```

Run `build/aurore-switch/jellyfin_deko_probe.nro` in application mode. It tests
actual GPU readback for 24 format/matrix/range combinations, negative pitch with
rotation, and libass/BGRA subtitle blending. It then plays the generated clips
through the production renderer at 720p and 1080p output, with NVTEGRA and CPU
decoding, and exercises pause/resume, exact seeking and subtitle toggling.
The subtitle case compares GPU output while paused with captions on and off.
The expanded suite also covers 48 spatial chroma regressions, 36 PQ/HLG color
comparisons and production-player offline resume cycles. The complete suite
passed 147 checks; see the [spatial color evidence](results/2026-12-04-chroma/README.md).
The zero-copy revision also compares paused H.264 720p/1080p, HEVC and Main10
GPU pixels against the same frames decoded with `nvtegra-copy`. Hardware playback
requires both `hwdec-current=nvtegra` and at least 350 shared-frame imports;
the software control requires zero shared imports.

`render_stages` records mapping creations/cache hits and mean CPU time waiting
for slot reuse, importing and submitting. Hardware playback requires more than
300 mapping hits and no more than 32 mapping creations per case. The asynchronous
render-call time measures CPU preparation/submission and any reuse stall, not
complete GPU execution; do not compare it directly with old synchronous timings
as a GPU speedup. Use EOF, frame counts, drops, A/V offset and control/pixel
checks alongside these stage counters. Clocks and thermal/mode conditions must
be recorded for controlled throughput comparisons.

Results are written to `/switch/jellyfin_nx/deko-test-results.jsonl` and verbose
local-clip mpv messages to `deko-test-mpv.log` in the same directory. Exit with +
and reopen FTP to retrieve them. A successful probe establishes the local GPU
pipeline; actual Jellyfin streaming, controller UI and audible/visible behavior
still require a production-app run and its `jellyfin-nx.log`.

## Audio-track switching candidate

The build-local SDL driver now checks shutdown and audio-service errors, avoids
invalid buffer indexing, and bounds waits for audio progress. Nine host driver
cases and 100 allocation-lifetime cycles passed. A Switch baseline completed
12 AC3 track reloads with nonzero PCM, but did not reproduce the reported silence
on the affected video. The uploaded candidate still needs that playback test;
these checks do not establish that the user's audio issue is resolved.

## Zero-copy and buffered rendering: 2026-12-03

The [optimized hardware run](results/2026-12-03-zero-copy-performance.jsonl)
passed all **55 checks** in application mode (`applet_type=0`): 27 color,
rotation and subtitle checks; four pixel comparisons against paused copy-back
frames; eight playback cases; eight shared-frame counters; eight mapping/timing
checks. All four decoded-frame comparisons (H.264 720p/1080p, HEVC, Main10)
had **zero pixel error**. [Decoder excerpts](results/2026-12-03-zero-copy-decoder.txt)
confirm non-copying `nvtegra` for all seven hardware playback cases and software
decoding for the control. Every case reached EOF without mpv/render errors.

| Optimized playback | Frames | Renderer / decoder drops | Mean CPU render call |
|---|---:|---:|---:|
| H.264 720p, 720p output | 359 | 1 / 0 | 0.175 ms |
| H.264 1080p 4 Mbps, 720p output | 359 | 1 / 0 | 0.179 ms |
| H.264 1080p 8 Mbps, 720p output | 360 | 1 / 0 | 0.176 ms |
| HEVC 1080p, 720p output | 360 | 1 / 0 | 0.176 ms |
| HEVC Main10 1080p, 720p output | 359 | 1 / 0 | 0.183 ms |
| H.264 1080p, 1080p output | 359 | 1 / 0 | 0.179 ms |
| H.264 controls + SRT | 403* | 1 / 0 | 0.531 ms |
| H.264 CPU decoding, 720p output | 359 | 1 / 0 | 1.698 ms |

Hardware cases created only 8-9 mappings each, then reused them for 350-395
frames. Mean CPU waits for slot reuse were 1.03-1.45 microseconds; mean import
time was 43-52 microseconds and mean submission time was 91-106 microseconds.
Maximum reported A/V offset was 33.3 ms during linear playback and 58.7 ms in
the controls case. Stable pause, resume, exact seeks in both directions,
subtitle text and a GPU pixel difference when toggling captions all passed.
`*` Seeks and paused redraws make the controls frame count non-linear.

Compared with the older 17-19 ms synchronous calls, CPU submission now returns
in about 0.18 ms for hardware playback without subtitles. This establishes
reduced main-thread blocking while maintaining the tested playback behavior;
it does **not** establish a comparable GPU execution speedup or increased maximum
decode throughput. This was one run using generated local 30 fps clips; clocks,
thermal state and handheld/docked mode were not recorded. Production Jellyfin
streaming and manual visual/audible acceptance were not rerun for this revision.

Tested probe SHA-256:
`23d04f2d0215b851b9164f3c90d4f3caff039a483aa29ae065b3d128d28b29da`.
The final build additionally drains the video queue before clearing command
memory during error recovery; that failure-only ordering change was built but
not exercised by this passing probe run.

Final production NRO SHA-256:
`b3d3426d4cbb0c008b41329e08b2756ed387781d1bfed7c876d202108ccfe721`.
It was installed over FTP and verified by downloading it again and matching
the SHA-256 hash.
The previous installed app is backed up locally under
`build/hardware-tests/2026-12-03-performance/installed-before-zero-copy.nro`
and on the SD card at
`/switch/jellyfin_nx/jellyfin_nx-before-zero-copy-0bc5bd5e.bak`.

## Lifetime fixes and memory stress test

`tests/test_playback_lifetimes.py` extracts the production reporting/shutdown
methods and shutdown subscription from `source/main.cpp` and compiles them
against lifecycle fakes with AddressSanitizer/UndefinedBehaviorSanitizer. It
checks 100 ordered reports, including failures, for retained payloads and
exercises shutdown with the player deleted between the exit event and `wait()`.
The report worker now releases its predecessor future after waiting. A pre-exit
hook reports/stops playback and clears UI pointers before Aurore destroys views.
Frame slots own their external NanoVG wrappers, including on constructor failure.

The first streaming stress run passed constructor rollback but stopped on its
first explicit reload with `MPV_ERROR_UNKNOWN_FORMAT`. The pinned mpv lavf
demuxer treats an empty forced-format string as a format name, rather than an
automatic-probing request. The player now selects MP4 or Matroska explicitly
from the supported Jellyfin stream URL and restores that same format after
loading an external SRT. Host regression assertions cover both containers and
query strings that must not affect container selection.

With the probe build option enabled, `jellyfin_memory_probe.nro` uses the saved
Switch login and the first two entries in the existing
`/switch/jellyfin_nx/playback-test-plan.json`. It uses production Jellyfin
negotiation, HTTPS callbacks, `VideoPlayer`, mpv and the renderer. It injects
constructor failures after each of the three wrapper registrations, then runs
12 player lifecycles, each with six seeks, three explicit reloads and three
subtitle off/on pairs. Non-direct streams implement seeks via production server
reloads. It does not write watch-progress reports to the server.

Results are written to `/switch/jellyfin_nx/memory-test-results.jsonl` and
streamed over nxlink when launched through it. Samples include live malloc
bytes, malloc arena size, process memory, registered/deferred NanoVG textures
and live imported mappings. Cleanup requires zero live imports and no texture
growth after warm-up. Across ten measured cycles after two warm-ups, live heap
growth must be at most 2 MiB and its fitted slope at most 4 KiB/cycle. These are
finite-run regression limits, not proof of absence of smaller/slower leaks;
allocator arena retention is reported separately from live allocations.

The original 64 KiB/cycle tolerance was tightened after a run showed repeatable
49.7 KiB/cycle retention despite returning all imported mappings and wrappers.
An isolation probe found stable heap sizes for renderer-only lifecycles, mpv
initialization, player setup without media, and Jellyfin metadata/subtitle HTTP
requests. Probe-only malloc-family wrappers then located two surviving
allocations per audio-device open in the SDK's SDL 2.28.5 Switch audio driver:
its 32 KiB backing pool was not freed, and its 16 KiB temporary buffer was
allocated twice into the same pointer inside the double-buffer initialization
loop. The trace showed nine surviving allocations at each site over nine
measured cycles, with no tracing-table overflow.

`sdl_audio_build.sh` verifies the installed SDL2 archive, SDL 2.28.5 source and
devkitPro patch hashes, then compiles only a corrected audio-driver object.
It allocates the temporary buffer once, checks both audio allocations and frees
the pool after closing the audio renderer. The object supplies the Switch audio
bootstrap before the original archive is scanned; other SDL2 objects and the
installed SDK are unchanged. It uses the SDK's generated configuration and the
Switch port's disabled dynamic API to match the archive ABI.

`tests/test_sdl_audio_lifetime.py` executes the generated driver's actual open
and close functions against hardware fakes under ASan/UBSan, checking 100
open/close cycles and allocation failure at all three allocation points. Host
sanitizer executables use `-no-pie` for a fixed executable address in Docker.

### Switch memory verification: 2026-12-03

The [final stress run](results/2026-12-03-memory-after-audio-fix.jsonl) completed
in application mode using two actual Jellyfin episodes in Direct Play through
the production HTTPS callbacks, `VideoPlayer`, NVTEGRA and deko3d:

- 12 player create/play/stop/destroy cycles;
- 72 validated native seeks, forward and backward;
- 36 explicit reloads and 36 subtitle off/on pairs;
- three successful injected constructor-failure rollback checks;
- zero live imported mappings and zero deferred textures after every teardown;
- registered NanoVG textures returned to the one persistent UI texture.

The [production-path log](results/2026-12-03-memory-production.log) confirms
non-copying NVTEGRA, SDL audio, H.264 sources at 640x360 and 704x396, and 1280x720
rendering. The session ran for about three minutes; frequent seeks/reloads make
its drop counters and A/V transition offsets unsuitable as steady throughput
or listening-quality measurements. No playback/render/HTTP failure was logged
in the final session. This automated run does not replace visual/audible user
acceptance or longer high-resolution soak testing.

The [before-fix trace](results/2026-12-03-memory-before-audio-fix.jsonl) measured
458,240 bytes of live-heap growth over nine post-warm-up intervals, with a fitted
slope of 50,911 bytes/cycle. [Resolved allocation sites](results/2026-12-03-memory-allocation-sites.txt)
identified the SDL audio buffers; the [component isolation run](results/2026-12-03-memory-isolation.jsonl)
had stable live heap after warm-up in each basic component.

After the SDL audio fix, live-heap growth fell to **15,600 bytes** over the same
nine intervals, with a fitted slope of **1,729 bytes/cycle**. Both identified
audio allocation sites disappeared from the trace, which reported zero table
overflow and no remaining positive per-site delta above 1 KiB. A smaller
residual heap drift remains unclassified; this finite run passes the documented
limits but does **not** prove leak freedom. Malloc arena and process-reservation
sizes are reported separately and must not be mistaken for live allocations.

Tested memory probe SHA-256:
`50017310cb393bda96c136c1a2fb65e05c3015cda758762215db6a127fa56f8a`.
Fixed production NRO SHA-256:
`a85ca3eafea126fac397edabdd186f7a3df45ae97a845cfab6ea0197168a8595`.
The production app is backed up before replacement and its installation is
verified by downloading it again and comparing SHA-256 hashes. Full local
artifacts and status are under `build/hardware-tests/2026-12-03-memory/`.

## Earlier copy-back Switch evidence: 2026-12-03

The [second run](results/2026-12-03-run2.jsonl) passed all 35 checks in
application mode: 24 format/matrix/range color checks, rotation with negative
pitch, two subtitle-blending checks and eight playback cases. GPU plane
readback also confirmed the uploaded luma values. [Decoder excerpts](results/2026-12-03-run2-decoder.txt)
confirm NVTEGRA activation for the hardware cases and CPU decoding for the
software control.

The [first run](results/2026-12-03-run1.jsonl) caught missing luma in the shader's
branch-dependent vector assembly: all 24 color checks and rotation failed,
although playback timing and subtitle blending passed. Sampling the planes
before branching and constructing YUV as a whole vector resolved those failures
on this toolchain. This is a measured shader workaround, not a general claim
about every uam compiler version.

| Second-run playback | Frames | Renderer / decoder drops | Mean render call |
|---|---:|---:|---:|
| H.264 720p, NVTEGRA, 720p output | 360 | 1 / 0 | 18.56 ms |
| H.264 1080p 4 Mbps, NVTEGRA, 720p output | 360 | 1 / 0 | 18.35 ms |
| H.264 1080p 8 Mbps, NVTEGRA, 720p output | 359 | 1 / 0 | 16.86 ms |
| HEVC 1080p, NVTEGRA, 720p output | 360 | 1 / 0 | 18.80 ms |
| HEVC Main10, NVTEGRA, 720p output | 359 | 1 / 0 | 16.93 ms |
| H.264 1080p, NVTEGRA, 1080p output | 359 | 1 / 0 | 17.89 ms |
| H.264 controls + SRT, NVTEGRA, 720p output | 400* | 1 / 0 | 18.93 ms |
| H.264 CPU decode, 720p GPU output | 359 | 1 / 0 | 18.94 ms |

All cases reached EOF without mpv/render errors. The maximum reported A/V offset
was 33.3 ms. The subtitle case verified stable pause, resume, forward/backward
seeks, subtitle text and an actual GPU pixel difference when toggling captions.
`*` Its seeks and redraws change the rendered-frame count; it is not a 360-frame
linear playback comparison. Render-call times include uploads and waits on the
UI/GPU queues, so they are not isolated shader execution times and cannot be
compared directly to the standalone software-render benchmark. This is one
run per revision, without recorded clocks/temperature/docked state.

Tested probe SHA-256:
`c99593b9ceeaaac6c6a806b8d8c1122ceae97b08a5b1f26c801ce3a01989b4ba`.
The production NRO was installed over FTP and verified by downloading it again:
`0bc5bd5e71c79f2f785d852702ced8670d09391ea7dd69aaaa637d7b07e0c1bd`.
The previous installed NRO is retained on the SD card as
`/switch/jellyfin_nx/jellyfin_nx-before-deko-54ee65dc.bak` and locally under
`build/hardware-tests/2026-12-03/installed-before-deko.nro`.

### Production app session

The [production log](results/2026-12-03-production.log) from 20:24:44-20:26:00 UTC
confirms `renderer_deko3d`, `hwdec_nvtegra_copy`, 1920x1080 H.264 input and
1280x720 output. This was a **server stream**, not a verified Direct Play session.
Three clear ten-second windows rendered 239/240/240 frames for a 23.976 fps
source. Main-thread CPU contribution was 5-11%, and render-call averages were
approximately 19.9-20.6 ms including synchronization. The log reports zero
decoder drops, three cumulative renderer drops across startup/seeks, A/V offset
between -3 and 0 ms, SDL audio at 48 kHz, seek/reload activity and subtitle
changes. Playback stopped and the app shut down cleanly, with no render or
playback errors in this session.

One manual-control window recorded 188 frames in 10.021 seconds without an
increase in renderer drops; it is not treated as an uninterrupted throughput
sample, and its cause is not established by this log. The user completed the
requested manual session but supplied no separate visual/audible assessment.
Pause/resume and both seek directions were independently verified by the local
GPU probe. Direct Play, HDR tone mapping and zero-copy sharing remain outside
this production-session evidence.
