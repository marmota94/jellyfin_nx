# Nintendo Switch playback benchmark

This standalone homebrew runs a test matrix against the pinned Switch libmpv and writes results on the console. The clips contain generated 30 fps video, a stereo AAC tone and a text caption track. The subtitle cases select a separate SRT in mpv so captions do not change the encoded video or audio. All video cases render into a software framebuffer. The test isolates media decoding and resizing from Jellyfin networking, deko3d texture uploads and app UI rendering.

## Build on a fresh host

Use a host FFmpeg with `libx264`, `libx265` and AAC encoding. From the repository root run:

```bash
bash tools/switch-playback-bench/prepare.sh
docker run --rm --user "$(id -u):$(id -g)" \
  -v "$PWD:/workspace" -w /workspace devkitpro/devkita64:20260219 \
  bash tools/switch-playback-bench/build.sh
```

The table shows target encoder bitrates. The preparation script prints the actual encoded bitrate from ffprobe and saves it in `build/switch-playback-bench/inputs.txt`. The output is `build/switch-playback-bench/jellyfin_nx_playback_bench.nro`.

## Measure on Switch

Copy the benchmark NRO under `/switch/` and run it from hbmenu in application mode. It plays a quiet test tone in the audio cases and runs for about three minutes. Leave the console on its usual clocks and record the clock, thermal state and handheld or docked mode. After the run, copy `/switch/jellyfin_nx_playback_bench.csv` somewhere safe before running the next trial. Repeat three times, then compare medians and note large variance.

| Test group | Comparisons |
|---|---|
| Source resolution | H.264 720p and 1080p, both targeting 4 Mbps and rendering to 720p |
| Source bitrate | H.264 1080p at 4 and 8 Mbps, both rendering to 720p |
| Codec and bit depth | H.264, HEVC and HEVC Main10 at 1080p and 4 Mbps, all rendering to 720p |
| Output resize | One H.264 1080p 4 Mbps clip rendered at 360p, 720p and 1080p |
| Decoder | Software and explicit NVTEGRA copy-back for each of the three codecs at 720p output |
| Local subtitles | H.264 baseline and NVTEGRA cases with separate SRT and SDL audio |
| Audio | Normal H.264 with SDL, H.264 with no audio, audio-only with SDL and audio-only with HOS |

Compare requested and actual `hwdec` values before attributing a change to hardware. Compare both drop counters, first-frame latency and render time. Successful runs should reach EOF with near 360 video frames and low drop counts, with a mean render time below the 33.3 ms frame budget. Audio-only runs intentionally render zero video frames. The CSV's `main_core2_pct` measures the main thread's time on zero-based core 2. The operating system or overlay reports overall core utilization, including other threads. A missing metric is shown as `-1` or `-`. To test production Direct Play and A/V sync, use Jellyfin NX playback logs with the same clips, subtitle selection and repeatable seek points.

## Repeat through Jellyfin NX

Copy the generated MP4 files from `build/switch-playback-bench/romfs/` to a temporary Jellyfin video library. For each clip, copy `track.srt` beside the file as `<clip basename>.eng.srt`. Scan the library. Play each case at the Original bitrate in Jellyfin NX, and confirm the debug overlay reports **Direct Play** before comparing measurements. Jellyfin may select another stream path for an unsupported source or server policy. Record that mode as a separate outcome.

Start with the H.264 1080p 4 Mbps control. Compare subtitles Off against the separate English SRT (SubRip in the track details), with the same stereo AAC track and position. Check that captions appear, audio remains audible and in sync, and the stream stays in Direct Play when you toggle captions or seek. Save the app log and benchmark CSV for each run. The standalone NRO uses local RomFS input and cannot establish Direct Play routing by itself.
