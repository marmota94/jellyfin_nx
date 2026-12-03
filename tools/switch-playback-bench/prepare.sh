#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
output=build/switch-playback-bench/romfs
mkdir -p "$output"
manifest=build/switch-playback-bench/inputs.txt
: > "$manifest"

cat > "$output/track.srt" <<'SRT'
1
00:00:01,000 --> 00:00:04,000
Jellyfin NX subtitle render test

2
00:00:05,000 --> 00:00:09,000
Read this caption while the tone plays.
SRT

clip() {
    local name="$1" size="$2" rate="$3" encoder="$4" format="$5"
    shift 5
    ffmpeg -nostdin -v error -y -filter_threads 1 \
        -f lavfi -i "testsrc2=size=$size:rate=30:duration=12" \
        -f lavfi -i 'sine=frequency=440:sample_rate=48000:duration=12' \
        -i "$output/track.srt" -map 0:v -map 1:a -map 2:s \
        -c:v "$encoder" -threads:v 2 -pix_fmt "$format" -g 60 -b:v "$rate" "$@" \
        -c:a aac -b:a 128k -ac 2 -c:s mov_text -metadata:s:s:0 language=eng \
        -movflags +faststart "$output/$name"
    printf "\n%s (target video bitrate %s)\n" "$name" "$rate" | tee -a "$manifest"
    ffprobe -v error -show_entries \
        stream=index,codec_name,profile,width,height,bit_rate,pix_fmt,channels,sample_rate \
        -of compact "$output/$name" | tee -a "$manifest"
}

clip h264-720p-4m.mp4 1280x720 4M libx264 yuv420p -preset veryfast
clip h264-1080p-4m.mp4 1920x1080 4M libx264 yuv420p -preset veryfast
clip h264-1080p-8m.mp4 1920x1080 8M libx264 yuv420p -preset veryfast
clip hevc-1080p-4m.mp4 1920x1080 4M libx265 yuv420p -preset ultrafast -x265-params pools=2:frame-threads=1:log-level=error
clip hevc10-1080p-4m.mp4 1920x1080 4M libx265 yuv420p10le -preset ultrafast -x265-params pools=2:frame-threads=1:log-level=error
