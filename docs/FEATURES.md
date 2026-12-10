# Playback and library features

## Using the new features

| Feature | Where / behavior |
| --- | --- |
| Offline library | Open **Offline library** from login, or **Settings → Downloads**. Completed downloads have Play buttons. Playback, embedded track selection, seeking, replay, and local resume work without a server connection. |
| Offline progress | Saved every ten seconds and on stop. Progress is uploaded when the original server/account is connected again. Pending updates remain on SD after network failure; a revision check protects newer local progress. Older downloads without metadata get local resume, without guessing a server identity. |
| Next episode | Enable **Settings → Player → Automatically play next episode**. At EOF a ten-second countdown offers Cancel or Next episode. The episode limit applies to the current viewing session; Off means unlimited. Manual next remains available. |
| Subtitle timing | The playback clock button adjusts delay in 0.25-second steps, from -10 to +10 seconds. Positive values show captions later. Values are saved per account and video, including offline playback. |
| Chapters | Open the playback chapter button, then choose a chapter. |
| Seek previews | Focus the timeline and scrub. Jellyfin Trickplay sprites are used when present; chapter images are the fallback. Missing metadata leaves normal seeking available. |
| Rolling RAM cache | The cyan band above timeline progress shows cached seek ranges within 120 seconds in each direction. Compressed packets and metadata have a 128 MiB forward / 128 MiB backward budget (mpv may exceed a limit by the packet being read); decoded frames and other player allocations are separate. High bitrates can shorten the range, and forward data must arrive first. Cached seeks also work with progressive server streams; misses retain the server restart fallback. No cache is written to the SD card. |
| Intro / credits | The skip button seeks to the end of the segment containing the current position. It uses server media-segment metadata, which requires a provider on the server. |
| Servers / accounts | **Settings → Account → Add server or account**, then sign in normally. Saved accounts appear on login and in Account settings. Switching keeps the other account's token; Sign out removes the active saved account. Passwords are never saved. |
| Music queue | Starting a track loads its album/playlist listing, bounded to 512 tracks. Previous/Next, Shuffle, and Repeat Off/All/One are in the music player. |
| Phone control | Enable **Settings → Player → Allow phone remote control** and scan the QR from a phone on the same network. The Switch hosts a browser remote on port 8080 with library icons, numbered episodes, search, and **Continue Watching**. The **Now on Switch** player controls playback and switches available audio and subtitle tracks. You can also open the displayed Switch address and enter its pairing code. The Switch keeps the Jellyfin account credentials. Disabling the remote or switching accounts invalidates pairing. |
| HDR to SDR | PQ and HLG video uses static metadata, linear gamut conversion to BT.709, and highlight rolloff for a 203-nit reference white. SDR and subtitle paths bypass this conversion. Dynamic HDR10+ / Dolby Vision metadata is not interpreted. |
| Docked output | Video follows the physical framebuffer up to 1920×1080. Docking/undocking rebuilds the render targets and redraws paused video. A dock configured for 720p stays at 720p. |

Native Jellyfin Direct Play supports H.264/HEVC up to 1080p with compatible stereo AAC in MP4/MKV. Other server streams retain the transcoding fallback. Original downloads still depend on the local decoder supporting their codec.

State is stored in `sdmc:/switch/jellyfin_nx/client-state.json` with bounded reads, atomic replacement and recovery files. Accounts, offline progress, and subtitle timing share a serialized store. Download media remains in `downloads/`.

## Verification

Host checks:

```sh
python3 tests/test_jellyfin.py
python3 tests/test_client_state.py
python3 tests/test_music_queue.py
python3 tests/test_autoplay.py
python3 tests/test_remote_control.py
python3 tests/test_local_remote.py
python3 tests/test_playback_lifetimes.py
python3 tests/test_video_cache.py
python3 tests/test_sdl_audio_lifetime.py
python3 tests/test_sdl_audio_playback.py
```

The expanded `jellyfin_deko_probe_package` includes independent PQ/HLG GPU color comparisons, tagged Main10 playback fixtures, and production `VideoPlayer` offline playback with seek, pause, subtitle-delay changes, reload, persisted resume, and texture cleanup checks. Its temporary media filename is unique; client-state checks use the separate `feature-probe-state` directory.

### Rolling cache, 2026-12-07

The Switch production NRO builds with the pinned mpv 0.39.0 backend. The host
cache test covers parsing, two-minute window clipping, gaps, progressive clock
offsets, stream replacement, native/server fallback decisions, subtitle preroll,
RAM options and timeline draw geometry. `tests/test_video_cache_mpv.py` passed
with Debian host libmpv 0.35.1: real paused forward/backward seeks, offset seeks
and delayed external subtitles used the cache without a stream reopen or
low-level seek. A 256 KiB budget per direction forced packet eviction over
eight seeks and stayed within the budget plus packet overhead. Autoplay,
playback lifetime and remote-control host regressions also passed.

These are host checks and a Switch cross-build. The cyan timeline appearance,
full application memory use and seek latency have not yet been checked on Switch.

### Switch browser remote, 2026-12-06

The direct browser remote was built, uploaded with SHA-256 readback verification,
and launched on the Switch. The HTTP page matched the final embedded source;
unpaired API requests returned 401. The live browser paired and loaded all eight
libraries without console errors. Mobile (390 × 844) and desktop (1280 × 900)
layout checks used a separate local catalog fixture.

The production HTTP playback test browsed to an Episode, verified playback-clock
advancement, paused with a stable position, sought to 30 seconds while paused,
resumed with clock advancement, then stopped successfully. This verifies command
and player-state behavior; it does not independently assess picture or sound.
Host HTTP integration, catalog-request cancellation, and the existing Jellyfin
HTTPS integration tests also passed.

Production NRO SHA-256:
`6c2e7c1ba0ea41c558f79a415b03bea8d572a37dab5d98ec2a90873e92be22dc`.
Sanitized HTTP and playback evidence is under
`build/hardware-tests/2026-12-06-local-remote/` (ignored by Git).
`tools/local_remote_switch_test.py` reruns the device test with the current
pairing code supplied in a private file. The previous installed NRO remains on SD
as `jellyfin_nx-before-direct-remote-20261206-154055.bak`.

### Switch verification, 2026-12-04

- The expanded probe passed all **99 checks**, including 36 PQ/HLG color comparisons, unchanged SDR and subtitle colors, exact zero-copy/copy-back comparisons, two production-player offline cycles with persisted resume, and ten playback cases. The fixtures include tagged PQ/HLG Main10, seeking/subtitles and a 1920×1080 render target.
- The production build before the final playlist-order correction passed two actual Jellyfin Direct Play cycles, driven through the remote-control API: PlayNow, pause, seek while paused, resume, subtitle selection, backward seek, subtitle disable, and stop. The server's playback-state reports confirmed the operations.
- Account persistence, queue transitions, autoplay cancellation/animation lifetimes, metadata validation, offline reporting, WebSocket framing/cancellation and previous audio/playback lifetime checks passed on the host.

Physical dock/undock transitions, music queue UI, account-switching UI, autoplay UI and a disconnected-to-reconnected offline sync remain manual device checks. Chapter previews and segment skipping require matching server metadata; their HTTP and parsing behavior was tested with the integration server.

Color-tested production SHA-256 after the spatial-color correction: `d11afd0831166d3c5663541ff4aacf1ec89d27f41951cb6093d25c5ae2d18584`.
Streaming-tested production before the playlist correction: `3358853763806297e8a5acfde4d991f1980a719f445274bf9472b9cdf0f278fc`.
Probe SHA-256: `88c7b2f9bacce0affe9e2024b6b4f31be7fb1775c02cd6552184f67a78ffdc56`.
Evidence is under `build/hardware-tests/2026-12-04-features/` (ignored by Git). The previous installed NRO is retained on SD as `jellyfin_nx-before-features-a85ca3ea.bak`.

A follow-up fix preserves custom playlist order, repeated tracks and their queue positions through the dedicated playlist endpoint. Its integration tests and Switch build passed. The final NRO is installed and its FTP readback matches the recorded SHA-256. Original preferences were restored byte-for-byte after collecting the production logs. The playlist-specific UI behavior remains a manual device check.

The subsequent screenshot investigation exposed spatial chroma loss that the
original flat-field tests missed. The shader correction passes all 48 new
spatial checks and the complete 147-check Switch suite. See the
[spatial chroma regression evidence](../tools/mpv-deko3d/results/2026-12-04-chroma/README.md).

### Audio-track switching candidate

The currently uploaded audio candidate has SHA-256
`8b6e8c072f86c2e9872b009e45b2f33c5cde4d6cc61181101164ec929ce50cae`.
The color-tested build is retained on SD as
`jellyfin_nx-before-audio-d11afd08.bak`.

SDL driver changes address confirmed buffer-state, shutdown, error-handling and
invalid-indexing problems. Nine host cases with sanitizers and 100 allocation
lifetime cycles passed. A separate Switch baseline completed 12 AC3 track
reloads with nonzero PCM, but did not reproduce the reported audio failure on
the affected video. The candidate is uploaded for user testing; its ability to
fix that failure remains unverified.
