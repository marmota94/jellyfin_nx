# Jellyfin NX

A Nintendo Switch homebrew starter for a Jellyfin client. The connection screen
uses [Aurore v1.1.0](https://github.com/JigSawFr/Aurore/releases/tag/v1.1.0),
with its Cadran theme and deko3d renderer. The server check runs in the background
through libcurl.

## Build

From the repository root, initialize the pinned Aurore submodule.

```sh
git submodule update --init
```

With CMake and devkitPro's `switch-dev`, `switch-curl` and `switch-zlib`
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
2. Select **Enter server URL** with **A** or by tapping the button. Enter your
   Jellyfin base URL, for example `https://jellyfin.example.com`. Include any
   configured base path such as `/jellyfin`. Plain HTTP also works on a trusted
   local network, for example `http://192.168.1.10:8096`.
3. Read the status on screen. Select the button again to try another URL or
   press **+** to exit.

The check sends a request to `/System/Info/Public` and expects an HTTP 200
JSON response. The app keeps the URL in memory for the current session.
HTTPS verifies the certificate and hostname. The NRO includes the
[Let's Encrypt ISRG Root X1 and X2 certificates](https://letsencrypt.org/certificates/)
for Switch firmware whose trust store lacks them.

Jellyfin NX is licensed under GPL-3.0-or-later because it uses Aurore's Cadran
UI. Aurore and its bundled assets retain their respective licenses in the
submodule.

- [Switch homebrew development setup](https://switchbrew.org/wiki/Setting_up_Development_Environment)
- [Jellyfin networking and base URL](https://jellyfin.org/docs/general/networking/)
