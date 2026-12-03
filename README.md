# Jellyfin NX

A Nintendo Switch homebrew starter for a Jellyfin client. The connection screen
uses [Aurore v1.1.0](https://github.com/JigSawFr/Aurore/releases/tag/v1.1.0),
with its Cadran theme and deko3d renderer. The server check runs in the background
through libcurl. Sign in to browse the movies, TV series, and other libraries
your Jellyfin account can access.

## Build

From the repository root, initialize the pinned Aurore submodule.

```sh
git submodule update --init
```

With CMake and devkitPro's `switch-dev`, `switch-curl`, `switch-zlib`, `switch-sdl2_mixer` and `switch-libmpv`
installed, build the app and check its NRO and asset headers.

```sh
CMAKE_BUILD_PARALLEL_LEVEL=4 make check
```

You can also build in the official devkitPro container.

```sh
docker run --rm --user "$(id -u):$(id -g)" -e CMAKE_BUILD_PARALLEL_LEVEL=4 \
  -v "$PWD:/workspace" -w /workspace devkitpro/devkita64:20260219 make check
```

The build produces `jellyfin_nx.nro` in the project root with the Aurore
resources bundled inside it.

## Run on Switch

1. Copy `jellyfin_nx.nro` to `/switch/jellyfin_nx/` on the SD card and launch it
   from the Homebrew Menu.
2. Enter your Jellyfin hostname or URL and username. Include a configured base
   path such as `/jellyfin`. A hostname uses HTTPS automatically. Enter your
   password with the masked keyboard, then select **Sign in**. Leave the
   password blank if your Jellyfin account has no password.
3. Home shows your Jellyfin profile, server, and libraries in the sidebar.
   Press **Y** to switch between the full sidebar and a compact icon rail.
   The app remembers your choice. Select **Settings** at the bottom of the
   sidebar or click both sticks (**L3 + R3**) to open it from the dashboard.
   Use **Search** to find titles across your libraries. Explore the featured
   movie carousel, Continue Watching, Next Up, and the latest movies and series.
4. Open a library to browse posters with **Search**, **Sort by**, and **L/R**
   page navigation. A show opens with season posters and cast. Open a season to
   see a list of episode thumbnails and watch status. **B** goes up a level.
5. Movie and episode details show available ratings, cast, and file specs.
   Select **Play** for fullscreen playback. Controls hide during playback.
   Press **X** or tap the video to show them, **A** to play or pause, or **B**
   to return to details. **ZR** plays the next episode from episode details or
   the player. Press **L/R** or use the seek icons to jump 5 seconds. The
   headphones, CC, and sliders icons open Audio, Subtitles, and Bitrate at
   your current position. Use the timeline for larger jumps. Bitrate offers
   Auto, Original, and four fixed rates. Original tries Direct Play for
   compatible files and uses the server stream when necessary. Direct Play
   supports in-place seeking and track changes when those tracks are available.
   Text subtitles render in the player using the size and background selected
   in Player settings. Image-based tracks can play when available to the local
   decoder.
   Playback progress is saved to Jellyfin for Continue Watching.
   Use the watch and favorite actions to update Jellyfin. When Jellyfin provides
   a remote trailer, **Trailer** shows a QR code to open it on a phone.
6. Select **Download** for the original video or a Jellyfin transcode capped at
   1080p or 720p. Files are saved to `/switch/jellyfin_nx/downloads/`. The
   **Downloads** settings panel shows SD usage and can delete selected files.
   A track's **Play** button opens the music
   player with cover art, a waveform, and synced lyrics when Jellyfin provides
   them from an LRC file. The player buffers up to 24 MiB of 48 kHz MP3 per
   track and uses the original audio when it fits that format.
7. Open **Settings** to choose Classic, Cinematic, Spotlight, or Poster Gallery,
   show or hide sections, adjust shelf sizes, change the title bar, theme, and
   background, or enable the poster screensaver. **Player** saves default
   bitrate, audio and subtitle languages, and the subtitle style preview.
   Changes to bitrate or track language during playback carry into the next
   episode.
   Press **+** to exit.

**Check connection** uses the public Jellyfin endpoint and accepts local HTTP.
Sign-in uses HTTPS. The app saves the server, account name, and Jellyfin session
token to `/switch/jellyfin_nx/session.json` on the SD card. It restores the
session when relaunched. The password is never saved. Keep the session file
private since it grants access to your Jellyfin account. Signing out removes
the file and asks Jellyfin to revoke the token.

### Troubleshooting

On Switch, Jellyfin NX writes to `/switch/jellyfin_nx/jellyfin-nx.log` on the SD
card. It records startup, navigation, network failures, and playback changes
with UTC timestamps and diagnostic codes. It keeps the current log and one
previous log, each capped at 256 KiB. After reproducing a problem, copy the
log from the SD card or retrieve it over FTP. The log omits credentials,
server URLs, account names, and media titles.

HTTPS verifies the certificate and hostname. The NRO includes the
[Let's Encrypt ISRG Root X1 and X2 certificates](https://letsencrypt.org/certificates/)
for Switch firmware whose trust store lacks them.

### Switch playback tests

Use the [standalone Switch playback benchmark](tools/switch-playback-bench/)
to compare codec, source bitrate, and software render size with generated
clips on the console. It keeps network and Jellyfin out of the measurement.
In Jellyfin NX, use **Y** during playback to check whether the same scene is
playing directly or through a server stream, and collect the app log to
compare playback performance and audio state.

Search the log for `video_perf`. Each 10-second window includes the number
of frames rendered, average software render and texture-upload time in
microseconds, and cumulative decoder and renderer drops when available.
The log also records source and output sizes, active hardware decoder, bitrate,
buffering, and A/V sync where mpv exposes them. On Switch, the main-thread
CPU counters include its time on core #2, the third core. They measure this
thread's contribution, while a system overlay measures total core load.

## GitHub Releases

The **Updates** panel can check for a stable release and install its verified
`jellyfin_nx.nro` asset. The app must be launched from
`/switch/jellyfin_nx/jellyfin_nx.nro`. Private releases require a GitHub
fine-grained token with Contents read access to this repository. Enter it in
Updates or provide `JELLYFIN_NX_GITHUB_TOKEN` at launch for authenticated
startup checks. The token stays in memory.

Build a release with CMake's `-DJELLYFIN_NX_BUILD_VERSION=X.Y.Z`, publish it
under `vX.Y.Z`, and attach the built NRO under the exact name `jellyfin_nx.nro`.

## Host integration test

Run `python3 tests/test_jellyfin.py` with a C++23 compiler, OpenSSL, pkg-config,
and libcurl development headers. It starts a local mock server over HTTPS and
checks sign-in, saved sessions, library browsing, search, posters, pagination,
media metadata, music requests, original downloads, and sign-out.

Jellyfin NX is licensed under GPL-3.0-or-later because it uses Aurore's Cadran
UI. Aurore and its bundled assets retain their respective licenses in the
submodule.

- [Switch homebrew development setup](https://switchbrew.org/wiki/Setting_up_Development_Environment)
- [Jellyfin networking and base URL](https://jellyfin.org/docs/general/networking/)
