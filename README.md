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

With CMake and devkitPro's `switch-dev`, `switch-curl`, `switch-zlib` and `switch-sdl2_mixer`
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
   Press **Y** or select the sidebar arrow to switch between the full sidebar
   and a compact icon rail. The app remembers your choice.
   Explore Continue Watching, Recent Movies, Recent Series, and Favorites as
   poster shelves. Select a title to open its details or browse its seasons.
4. Open a library to browse its posters. Use **Search** to find titles inside
   the current folder or its subfolders and **L/R** to change pages. Select
   a poster to open a folder, season, or title details. **B** goes up a level.
5. Open a movie or episode to read its synopsis and cast. Choose a media version
   to see its codec, file size, and tracks. Preferred audio and subtitle
   languages are saved for future video playback support.
6. Select **Download original** on a movie, episode, or track to save it to
   `/switch/jellyfin_nx/downloads/`. You can browse while the download runs or
   cancel it from the progress bar. A track's **Play** button opens the music
   player with cover art, a waveform, and synced lyrics when Jellyfin provides
   them from an LRC file. The player buffers up to 24 MiB of MP3 audio per track.
7. Open **Settings** from the sidebar. **Appearance** has the app language,
   theme, and poster-colored backgrounds. **Libraries** has page size and
   grouping. **Account** shows the signed-in user and server, with connection
   testing and sign-out. Preferences persist on the SD card. **About** shows
   app and server versions.
   Press **+** to exit.

**Check connection** uses the public Jellyfin endpoint and accepts local HTTP.
Sign-in uses HTTPS. The app saves the server, account name, and Jellyfin session
token to `/switch/jellyfin_nx/session.json` on the SD card. It restores the
session when relaunched. The password is never saved. Keep the session file
private since it grants access to your Jellyfin account. Signing out removes
the file and asks Jellyfin to revoke the token.
HTTPS verifies the certificate and hostname. The NRO includes the
[Let's Encrypt ISRG Root X1 and X2 certificates](https://letsencrypt.org/certificates/)
for Switch firmware whose trust store lacks them.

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
