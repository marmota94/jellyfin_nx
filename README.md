# Jellyfin NX

A Nintendo Switch homebrew Jellyfin client for browsing and playing movies,
episodes, and music. It uses [Aurore v1.1.0](https://github.com/JigSawFr/Aurore/releases/tag/v1.1.0)
with Cadran, mpv, NVTEGRA hardware decoding, and deko3d rendering.

## Screenshots

Fresh captures from Jellyfin NX running on a Nintendo Switch, using the
Spanish interface and Midnight Blue theme.

| Home | Movie library |
| --- | --- |
| ![Home dashboard with featured movies and Continue Watching](docs/screenshots/home.jpg) | ![Movie library with poster grid, search, sorting, and pagination](docs/screenshots/library.jpg) |
| **Title details** | **Appearance settings** |
| ![Movie details with playback controls, synopsis, and cast](docs/screenshots/details.jpg) | ![Appearance settings for language, theme, backgrounds, and screensaver](docs/screenshots/settings.jpg) |

## Features

- Zero-copy NVTEGRA/deko3d video, local subtitles, and PQ/HLG HDR-to-SDR conversion.
- Handheld output and display-aware rendering up to 1920×1080 when docked.
- Offline downloads with local resume and progress synchronization to the original account.
- Movies and episodes save their current position on exit and resume from it when reopened.
- Optional next-episode countdown with Cancel and a viewing-session episode limit.
- Per-video subtitle delay, chapter selection, seek thumbnails, and intro/credit skipping.
- Saved servers/accounts, music queues with shuffle/repeat, and a browser remote for phones and desktops.

Previews and intro/credit skipping require the corresponding server metadata.
Native Direct Play supports compatible H.264/HEVC MP4/MKV sources with suitable
audio; other sources use Jellyfin's server stream. See the
[feature guide](docs/FEATURES.md) for settings, limits, and verification status.

## Build

Initialize the pinned Aurore submodule:

```sh
git submodule update --init
```

With CMake, Python 3, devkitPro's `switch-dev`, `switch-curl`, `switch-zlib`,
`switch-sdl2_mixer`, and `switch-libmpv` installed:

```sh
make check
```

Or use the verified devkitPro container:

```sh
docker run --rm --user "$(id -u):$(id -g)" \
  -v "$PWD:/workspace" -w /workspace \
  devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282 \
  make check
```

Builds use all CPUs visible to the host/container. Set
`CMAKE_BUILD_PARALLEL_LEVEL=4` (or another count) to override this. The private
mpv backend and local SDL audio-driver object check pinned archive/source hashes
and leave the installed SDK archives unchanged. See the
[backend build notes](tools/mpv-deko3d/README.md) before changing SDK versions.

The build produces `jellyfin_nx.nro` in the project root, with its resources
bundled. CMake's packaged output is also in `build/aurore-switch/`.

## Run on Switch

1. Copy `jellyfin_nx.nro` to `/switch/jellyfin_nx/` and launch it from hbmenu in
   **application mode**.
2. Enter your Jellyfin URL, including any configured base path such as
   `/jellyfin`, and sign in. Hostnames default to HTTPS. Check connection also
   accepts local HTTP, but sign-in and playback require HTTPS.
3. Browse libraries, Search, Continue Watching, Next Up, and latest items.
   **Y** changes the dashboard sidebar; **L3 + R3** opens Settings from Home.
   Library pages support Search, Sort by, and **L/R** pagination. **B** goes back.
4. Open a movie or episode and select **Play**. Controls hide during playback;
   press **X** or tap the picture to show them. **A** plays/pauses; **L/R** seeks
   five seconds; the timeline handles larger jumps. **ZR** selects the next
   episode when available. Audio, CC, and Bitrate menus retain your position.
   The clock control adjusts subtitle delay; positive values display captions
   later. Chapter and skip controls use metadata supplied by the server.
   A cyan band above the timeline marks video available for cached seeking,
   within two minutes ahead of or behind the current position. The RAM packet
   cache has a 256 MiB budget (128 MiB per direction); high bitrates can shorten
   the available range. Forward video fills as the server sends it. Seeks
   outside the cache use the server or normal Direct Play seeking.
   Active video keeps the Switch awake. Normal idle behavior returns when you
   pause or exit playback. Leaving an episode or movie updates its resume
   position immediately and reports it to Jellyfin. A fresh app launch reads
   the saved position from the server.
5. Download originals or server transcodes capped at 1080p/720p to
   `/switch/jellyfin_nx/downloads/`. **Settings → Downloads** shows SD usage,
   plays completed files, and deletes selected downloads. **Offline library**
   is also available from login. Local resume works without a connection;
   pending progress is synchronized to the matching server/account later.
6. Music supports cover art, a waveform, and synced LRC lyrics when available.
   Album/playlist queues hold up to 512 tracks, with Previous/Next, Shuffle,
   and Repeat Off/All/One. Playlist order and repeated entries are preserved.
   Each track buffers at most 24 MiB of compatible 48 kHz MP3; originals are
   used when suitable, otherwise Jellyfin transcodes the audio.
7. **Settings → Player** controls bitrate, languages, subtitle style, next-episode
   autoplay, episode limits, and phone remote control. The subtitle example uses
   the same Switch font and rendering as plain-text playback subtitles. Use it
   to preview text size, outline, and background opacity. See the
   [browser remote guide](#browser-remote) for pairing and controls.
   **Settings → Account** adds or switches saved servers/accounts.
   Appearance, dashboard, library, and update settings are available separately.
8. Press **+** to exit.

Playback progress, watched state, and favorites integrate with Jellyfin.
Session/state files in `/switch/jellyfin_nx/` contain account tokens; keep them
private. Passwords are never saved. Sign out removes the active saved account
and asks the server to revoke its token. Other saved accounts remain available.

## Browser remote

Enable **Settings → Player → Allow phone remote control** and keep Jellyfin NX
open. From a phone or desktop on the same network, open
`http://<Switch-IP>:8080` and enter the displayed pairing code. Scanning the
Switch's QR code pairs a phone browser automatically.

- Browse libraries, seasons, albums, and playlists. Search across libraries and
  select a result to play it on the Switch. Library icons identify the media
  type, and episode lists include episode numbers.
- Select a title under **Continue Watching** to resume from its saved Jellyfin
  position.
- Use **Now on Switch** for pause/resume, 10-second jumps, previous/next, and
  stop. Drag the timeline when the duration is available, or open **Jump to
  time** and enter a position in seconds.
- Open **Audio & subtitles** during video playback to switch tracks or turn
  subtitles off. The available tracks depend on the current stream.
- If the Switch becomes unreachable, the remote retries automatically with
  longer intervals. Status polling pauses while the browser tab is hidden.

Use the HTTP remote on your trusted local network. The Switch keeps the
Jellyfin account credentials. Disabling the remote or switching accounts
invalidates the pairing code.

The browser remote controls playback on the Switch. The screenshots below
show the web interface using a sample library.

| Browser home | Episode list and player controls |
| --- | --- |
| ![Browser home with Continue Watching and distinct library icons](docs/screenshots/web-remote-home.jpg) | ![Numbered episodes with audio and subtitle menus open in Now on Switch](docs/screenshots/web-remote-player.jpg) |

**Phone layout**

<img src="docs/screenshots/web-remote-mobile.jpg" alt="Browser remote on a phone with Continue Watching and the playback dock" width="390">

## Diagnostics and verification

The app writes `jellyfin-nx.log` and one previous log under
`/switch/jellyfin_nx/`, each capped at 256 KiB. Logs contain UTC timestamps,
fixed diagnostic events, and numeric codes, without credentials, server URLs,
account names, or media titles. Retrieve them over FTP after reproducing a bug.
HTTPS verifies certificates and hostnames; ISRG Root X1/X2 are bundled for Switch
firmware whose trust store lacks them.

Press **Y** in the video player for playback details and graphs of buffered
video (seconds) and audio/video sync drift (milliseconds) over the last
30 seconds. `video_perf` log windows
record frame counts, decoder/renderer drops, source/output size, decoder,
bitrate, buffering, and A/V sync where available. `deko_render_avg_us` measures
CPU preparation/submission and frame-slot reuse waits; it is not complete GPU
execution time. Native NVTEGRA input is shared directly; software decoding uses
YUV uploads. Desktop playback retains software rendering.

### Hardware results

- The spatial-color correction passed **147 Switch probe checks**, including
  48 independent spatial chroma checks, SDR/HDR conversion, subtitle pixels,
  native/copy-back comparisons, offline resume, and ten playback cases.
  The earlier flat-color tests missed collapsed chroma axes; the
  [before/after evidence](tools/mpv-deko3d/results/2026-12-04-chroma/README.md)
  records the reproduced defect and fix.
- Two actual Jellyfin Direct Play runs exercised remote play, pause/resume,
  forward/backward seeking, subtitle changes, and stop.
- Physical dock/undock, some new UI flows, and disconnected-to-reconnected
  offline sync remain manual device checks. The [feature guide](docs/FEATURES.md)
  separates these from automated results.

**Repeated audio-track changes are still under investigation.** The uploaded
audio candidate fixes confirmed SDL buffer-state hangs, error/shutdown handling,
and invalid indexing. Nine driver state tests and 100 allocation-lifetime cycles
pass on the host. A separate Switch baseline passed twelve AC3 track-change
reloads with nonzero PCM, but did not reproduce the reported loss on the affected
video. The candidate is not yet a verified fix for that report.

The `jellyfin_audio_switch_probe_package` diagnostic compares retained versus
recreated audio output and records decoder state, audio clocks, and PCM activity.
The [GPU probe](tools/mpv-deko3d/README.md) and
[standalone playback benchmark](tools/switch-playback-bench/README.md) document
fixture generation, targets, and result interpretation. Device runs share one
Switch and are sequential; independent host work can run in parallel.

### Host tests

Use a C++23 compiler, OpenSSL, pkg-config, libcurl and nlohmann-json development
headers. Driver tests also need the pinned SDK headers/source preparation.
The cache policy/drawing test needs mpv headers. With host libmpv and FFmpeg
installed, `python3 tests/test_video_cache_mpv.py` also exercises real cached
seeks through a non-seekable callback and eviction under a small RAM budget.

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

With Node.js, Playwright, and its Chromium browser installed, run
`node tests/test_local_remote_ui.cjs` for browser pairing, navigation, search,
playback controls, hidden-tab polling, and expired pairing checks.

The HTTPS integration test covers sessions, libraries, metadata, ordered playlist
entries, downloads, offline reports, and sign-out. Driver tests use ASan/UBSan
hardware fakes: they establish state/lifetime behavior, not audible Switch output.

## GitHub Releases

**Settings → Updates** checks stable releases and can install a verified
`jellyfin_nx.nro` asset when launched from `/switch/jellyfin_nx/jellyfin_nx.nro`.
Private releases need a fine-grained GitHub token with Contents read access;
enter it in Updates or supply `JELLYFIN_NX_GITHUB_TOKEN`. It remains in memory.

Build releases with `-DJELLYFIN_NX_BUILD_VERSION=X.Y.Z`, publish under `vX.Y.Z`,
and attach the NRO as `jellyfin_nx.nro`. Pushing a source commit does not publish
a release asset.

## License

GPL-3.0-or-later. Aurore and its bundled assets retain their respective licenses
in the submodule. In the app, open **Home → About** for third-party credits.

- [Switch development setup](https://switchbrew.org/wiki/Setting_up_Development_Environment)
- [Jellyfin networking and base URL](https://jellyfin.org/docs/general/networking/)
