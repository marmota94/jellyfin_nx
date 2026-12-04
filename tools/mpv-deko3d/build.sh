#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source /opt/devkitpro/switchvars.sh
output="${1:-build/mpv-deko3d}"
mkdir -p "$output"
archive="$PORTLIBS_PREFIX/lib/libmpv.a"
echo '639edba2717f172a6007ccecf3fbda2e117d0afabc75eceea48014bc60387dd0  '"$archive" | sha256sum -c -
if [ ! -s "$output/mpv.tar.gz" ]; then
    curl -fL https://codeload.github.com/mpv-player/mpv/tar.gz/refs/tags/v0.39.0 -o "$output/mpv.tar.gz"
fi
echo '2ca92437affb62c2b559b4419ea4785c70d023590500e8a52e95ea3ab4554683  '"$output/mpv.tar.gz" | sha256sum -c -
if [ ! -d "$output/mpv-0.39.0" ]; then
    tar -xzf "$output/mpv.tar.gz" -C "$output"
fi
python3 tools/mpv-deko3d/prepare.py "$output"
aarch64-none-elf-gcc $CPPFLAGS $CFLAGS -std=gnu11 -Werror \
    -I"$output" -I"$output/mpv-0.39.0" -I"$output/mpv-0.39.0/video/out" -Isource \
    -c "$output/libmpv_sw.c" -o "$output/video_out_libmpv_sw.c.o"
cp "$archive" "$output/libmpv_deko.a"
aarch64-none-elf-ar rcs "$output/libmpv_deko.a" "$output/video_out_libmpv_sw.c.o"
