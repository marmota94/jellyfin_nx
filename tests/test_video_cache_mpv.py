#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Real host libmpv smoke test for cached seeks through a non-seekable callback.

Requires host g++, libmpv and ffmpeg. Uses production options, range parsing
and seek methods, with null A/V outputs. This does not test Switch hardware.
"""
from pathlib import Path
import ctypes.util
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "source/video_player.cpp").read_text()


def method(signature):
    start = source.index(signature)
    opening = source.index("\n    {", start) + 5
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


start = source.index('        setOption("cache", "yes");')
end = source.index('        setOption("audio-channels"', start)
program = r'''
#include "video_cache.hpp"
#include <mpv/stream_cb.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

namespace diagnostics { template<class... T> void log(T...) {} }
static std::string filename;
static std::atomic<int> opens = 0, closes = 0;
static int openStream(void*, char*, mpv_stream_cb_info* info) {
    FILE* file = std::fopen(filename.c_str(), "rb");
    if (!file) return MPV_ERROR_LOADING_FAILED;
    ++opens;
    info->cookie = file;
    info->read_fn = [](void* p, char* output, uint64_t n) -> int64_t { return std::fread(output,1,n,static_cast<FILE*>(p)); };
    info->close_fn = [](void* p) { std::fclose(static_cast<FILE*>(p)); ++closes; };
    // No seek or size callbacks, exactly like the progressive HTTP path.
    return 0;
}
struct Player {
    struct Source { bool seekable = false; } current;
    struct Streams { Source* current; } streams{&current};
    mpv_handle* handle = nullptr;
    bool awaitingStart = false;
    double startSeconds = 0, elapsed = 0, duration = 360;
    std::vector<video_cache::Range> cacheRanges;
    bool isPlaying() const { return true; }
    double position() const { return startSeconds + elapsed; }
    void setOption(const char* key, const char* value) {
        if (mpv_set_option_string(handle,key,value) < 0) throw std::runtime_error(key);
    }
    Player(bool small) {
        handle = mpv_create(); assert(handle);
        setOption("config","no"); setOption("terminal","no");
        setOption("vo","null"); setOption("ao","null"); setOption("pause","yes");
        setOption("demuxer","lavf"); setOption("demuxer-lavf-format","mp4");
''' + source[start:end] + r'''
        if (small) {
            setOption("demuxer-max-bytes","256KiB");
            setOption("demuxer-max-back-bytes","256KiB");
        }
        assert(mpv_initialize(handle) >= 0);
        assert(mpv_stream_cb_add_ro(handle,"jellyfinnx",nullptr,openStream) >= 0);
        const char* args[]{"loadfile","jellyfinnx://fixture.mp4",nullptr};
        assert(mpv_command(handle,args) >= 0);
    }
    ~Player() { mpv_terminate_destroy(handle); }
''' + method("    bool seekTo(double seconds)") + "\n" + method("    void refreshCache()") + r'''
    double number(const char* key) {
        double value = -1; mpv_get_property(handle,key,MPV_FORMAT_DOUBLE,&value); return value;
    }
    int64_t cacheNumber(const char* key) {
        mpv_node cache{};
        assert(mpv_get_property(handle,"demuxer-cache-state",MPV_FORMAT_NODE,&cache) >= 0);
        const auto* node = video_cache::member(cache,key);
        int64_t value = node && node->format == MPV_FORMAT_INT64 ? node->u.int64 : -1;
        mpv_free_node_contents(&cache); return value;
    }
    template<class F> void until(F condition) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        do {
            const auto* e = mpv_wait_event(handle,.02);
            if (e->event_id == MPV_EVENT_END_FILE) throw std::runtime_error("unexpected end of file");
            refreshCache();
            if (condition()) return;
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error("timed out waiting for playback/cache");
    }
    void seek(double target) {
        elapsed = number("time-pos");
        if (!seekTo(target)) {
            std::cerr << "Rejected " << target << " from " << position() << " ranges";
            for (auto r : cacheRanges) std::cerr << " [" << r.start << ',' << r.end << ']';
            std::cerr << std::endl;
            throw std::runtime_error("cached target rejected");
        }
        until([&] { return std::abs(number("time-pos")-(target-startSeconds)) < .3; });
        elapsed = number("time-pos");
        int paused = 0;
        assert(mpv_get_property(handle,"pause",MPV_FORMAT_FLAG,&paused) >= 0 && paused);
    }
};
int main(int argc, char** argv) {
    assert(argc == 2); filename = argv[1];
    {
        Player p(false);
        p.until([&] { return !p.cacheRanges.empty() && p.cacheRanges.back().end >= 110 && p.number("time-pos") >= 0; });
        const auto initial = p.cacheNumber("debug-low-level-seeks");
        assert(p.number("demuxer-cache-duration") < 125); // 120 seconds plus demux granularity.
        p.seek(90);
        p.until([&] { return video_cache::contains(p.cacheRanges, 30); });
        p.seek(30);
        p.startSeconds = 600; p.duration = 960;
        p.seek(650); // Server resume offset: media 650 -> local stream 50.
        assert(mpv_set_property_string(p.handle,"demuxer-lavf-format","srt") >= 0);
        const char* subtitles[]{"sub-add","memory://1\n00:00:00,000 --> 00:06:00,000\nCached subtitles\n","select",nullptr};
        assert(mpv_command(p.handle,subtitles) >= 0);
        assert(mpv_set_property_string(p.handle,"demuxer-lavf-format","mp4") >= 0);
        double delay = 2;
        assert(mpv_set_property(p.handle,"sub-delay",MPV_FORMAT_DOUBLE,&delay) >= 0);
        p.seek(670);
        assert(!p.seekTo(950)); // Miss must be handed back to App's server restart.
        assert(opens == 1 && p.cacheNumber("debug-low-level-seeks") == initial);
        assert(p.cacheNumber("file-cache-bytes") == -1); // No disk cache.
        std::cout << "PASS: real libmpv paused forward/backward/offset cached seeks, no stream reopen or low-level seek\n";
    }
    assert(opens == closes);
    {
        Player p(true);
        p.until([&] { return !p.cacheRanges.empty() && p.number("time-pos") >= 0 && p.cacheNumber("fw-bytes") >= 240*1024; });
        for (int i=0; i<8; ++i) {
            p.refreshCache();
            const double end = p.cacheRanges.back().end;
            p.seek(end - .5);
            p.until([&] { return !p.cacheRanges.empty() && p.cacheRanges.back().end > end + 1
                && p.cacheNumber("fw-bytes") >= 240*1024; });
            const auto total = p.cacheNumber("total-bytes");
            assert(total > 0 && total < 600*1024); // Budget plus one packet.
        }
        assert(p.cacheRanges.front().start > 1); // Old packets were evicted.
        assert(!p.seekTo(0)); // Evicted backward data is a cache miss.
        std::cout << "PASS: repeated cached seeks under byte pressure, bounded packet RAM and backward eviction\n";
    }
    assert(opens == closes);
}
'''

headers = Path("/opt/devkitpro/portlibs/switch/include")
include = ["-I" + str(headers)] if headers.exists() else []
library = ctypes.util.find_library("mpv")
if not library:
    raise SystemExit("Host libmpv is required for this smoke test")
with tempfile.TemporaryDirectory() as temp:
    temp = Path(temp)
    fixture, cpp, exe = temp / "fixture.mp4", temp / "cache.cpp", temp / "cache"
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                    "testsrc2=size=160x90:rate=4", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
                    "-t", "360", "-c:v", "libx264", "-preset", "ultrafast", "-g", "8", "-bf", "0",
                    "-b:v", "400k", "-minrate", "400k", "-maxrate", "400k", "-bufsize", "800k",
                    "-x264-params", "nal-hrd=cbr", "-c:a", "aac", "-ac", "2", "-b:a", "96k",
                    "-movflags", "frag_keyframe+empty_moov+default_base_moof", str(fixture)], check=True)
    cpp.write_text(program)
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-I" + str(root / "source"), *include, str(cpp), "-l:" + library, "-o", str(exe)], check=True)
    subprocess.run([str(exe), str(fixture)], check=True, timeout=90)
