#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
output=build/switch-playback-bench
source /opt/devkitpro/switchvars.sh
for clip in h264-720p-4m h264-1080p-4m h264-1080p-8m hevc-1080p-4m hevc10-1080p-4m; do
    test -s "$output/romfs/$clip.mp4" || { echo "Run prepare.sh first" >&2; exit 1; }
done
aarch64-none-elf-gcc $CPPFLAGS $CFLAGS -std=gnu11 -Wall -Wextra -Werror \
    -c tools/switch-playback-bench/probe.c -o "$output/probe.o"
aarch64-none-elf-g++ -specs="$DEVKITPRO/libnx/switch.specs" $LDFLAGS -Wl,--gc-sections \
    "$output/probe.o" $(aarch64-none-elf-pkg-config --static --libs mpv) -lnx -o "$output/probe.elf"
/opt/devkitpro/tools/bin/nacptool --create 'Jellyfin NX Playback Benchmark' 'Jellyfin NX' 0.1.0 "$output/probe.nacp"
/opt/devkitpro/tools/bin/elf2nro "$output/probe.elf" "$output/jellyfin_nx_playback_bench.nro" \
    --nacp="$output/probe.nacp" --romfsdir="$output/romfs"
