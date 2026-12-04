#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source /opt/devkitpro/switchvars.sh
output="$1"
mkdir -p "$output"
echo "c9b56659800a8fd5304f3ddf1e7647e707ffc4b7d60b3073286ce5ae2b233429  $PORTLIBS_PREFIX/lib/libSDL2.a" | sha256sum -c -
if [ ! -s "$output/SDL2-2.28.5.tar.gz" ]; then
    curl -fL https://libsdl.org/release/SDL2-2.28.5.tar.gz -o "$output/SDL2-2.28.5.tar.gz"
fi
if [ ! -s "$output/SDL2-2.28.5.patch" ]; then
    curl -fL https://raw.githubusercontent.com/devkitPro/pacman-packages/master/switch/SDL2/SDL2-2.28.5.patch -o "$output/SDL2-2.28.5.patch"
fi
echo "332cb37d0be20cb9541739c61f79bae5a477427d79ae85e352089afdaf6666e4  $output/SDL2-2.28.5.tar.gz" | sha256sum -c -
echo "eb2da665a014dc540ad3dfeb62b3f7c5e15ae090ebdd631fe8b78c1f272c7aa0  $output/SDL2-2.28.5.patch" | sha256sum -c -
if [ ! -d "$output/SDL2-2.28.5" ]; then tar -xzf "$output/SDL2-2.28.5.tar.gz" -C "$output"; fi
python3 tools/mpv-deko3d/sdl_audio_prepare.py "$output"
aarch64-none-elf-gcc $CPPFLAGS $CFLAGS -std=gnu11 -Werror \
    -I"$output/SDL2-2.28.5/include" -I"$output/SDL2-2.28.5/src" \
    -c "$output/SDL2-2.28.5/src/audio/switch/SDL_switchaudio.c" -o "$output/SDL_switchaudio.o"
