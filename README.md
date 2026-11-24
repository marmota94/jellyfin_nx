# Jellyfin NX

A Nintendo Switch homebrew starter for a Jellyfin client. It opens a console
screen and checks a Jellyfin server using its public system information endpoint.
The starter uses C, libnx and libcurl. It is ready to extend with sign-in, library
browsing and playback.

## Build

Install devkitPro with the `switch-dev`, `switch-curl` and `switch-zlib`
packages, then run:

```sh
make check
```

Or build in the official devkitPro container:

```sh
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/workspace" -w /workspace devkitpro/devkita64:20260219 make check
```

The build produces `jellyfin_nx.nro` in the project root. The check verifies its
NRO header.

## Run on Switch

1. Copy `jellyfin_nx.nro` to `/switch/jellyfin_nx/` on the SD card and launch it
   from the Homebrew Menu.
2. Press **A** and enter the Jellyfin base URL over HTTP on a trusted local network,
   for example `http://192.168.1.10:8096`. Include any configured base path,
   such as `/jellyfin`.
3. Read the status on screen. Press **A** to try another URL or **+** to exit.

The check sends a request to `/System/Info/Public` and expects an HTTP 200
JSON response. The app keeps the URL in memory for the current session.

- [Switch homebrew development setup](https://switchbrew.org/wiki/Setting_up_Development_Environment)
- [Jellyfin networking and base URL](https://jellyfin.org/docs/general/networking/)
