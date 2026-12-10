#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise production cache parsing, seek routing and timeline drawing on host.

Uses the real mpv node/API declarations with small property/command and drawing
fakes. No server or Switch is required. Run with host g++ and mpv headers.
"""
from pathlib import Path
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


timeline = source[source.index("class PlaybackTimeline :"):source.index("} // namespace")]
settings_start = source.index('        setOption("cache", "yes");')
settings_end = source.index('        setOption("audio-channels"', settings_start)
settings = source[settings_start:settings_end]

program = r'''
#include "video_cache.hpp"
#include <cassert>
#include <array>
#include <limits>
#include <map>
#include <string>
#include <iostream>

using video_cache::Range;
struct Fixture {
    std::array<mpv_node, 2> endpoints{};
    std::array<char*, 2> endpointKeys{const_cast<char*>("start"), const_cast<char*>("end")};
    mpv_node_list rangeList{2, endpoints.data(), endpointKeys.data()};
    mpv_node range{};
    mpv_node_list rangesList{1, &range, nullptr};
    mpv_node ranges{};
    char* rangesKey = const_cast<char*>("seekable-ranges");
    mpv_node_list stateList{1, &ranges, &rangesKey};
    mpv_node state{};
    Fixture() {
        for (auto& endpoint : endpoints) endpoint.format = MPV_FORMAT_DOUBLE;
        range.format = MPV_FORMAT_NODE_MAP; range.u.list = &rangeList;
        ranges.format = MPV_FORMAT_NODE_ARRAY; ranges.u.list = &rangesList;
        state.format = MPV_FORMAT_NODE_MAP; state.u.list = &stateList;
        set(0, 120);
    }
    void set(double first, double last) { endpoints[0].u.double_ = first; endpoints[1].u.double_ = last; }
};
static Fixture fixture;
struct mpv_handle { bool propertyFails = false, nativeSeekable = false; int commandResult = 0, frees = 0, commands = 0; double target = -1, subtitleDelay = 0; };
extern "C" int mpv_get_property(mpv_handle* handle, const char* name, mpv_format format, void* output) {
    if (handle->propertyFails) return MPV_ERROR_PROPERTY_UNAVAILABLE;
    if (std::string_view(name) == "demuxer-cache-state") {
        assert(format == MPV_FORMAT_NODE); *static_cast<mpv_node*>(output) = fixture.state; return 0;
    }
    if (format == MPV_FORMAT_DOUBLE) {
        assert(std::string_view(name) == "sub-delay" || std::string_view(name) == "audio-delay");
        *static_cast<double*>(output) = std::string_view(name) == "sub-delay" ? handle->subtitleDelay : 0;
        return 0;
    }
    assert(std::string_view(name) == "seekable" && format == MPV_FORMAT_FLAG);
    *static_cast<int*>(output) = handle->nativeSeekable; return 0;
}
static mpv_handle fake;
extern "C" void mpv_free_node_contents(mpv_node*) { ++fake.frees; }
extern "C" int mpv_command_async(mpv_handle* handle, uint64_t, const char** args) {
    assert(std::string_view(args[0]) == "seek" && std::string_view(args[2]) == "absolute+exact");
    ++handle->commands; handle->target = std::stod(args[1]); return handle->commandResult;
}
namespace diagnostics { template<class... T> void log(T...) {} }
struct Player {
    struct Source { bool seekable = false; } current;
    struct Streams { Source* current; } streams{&current};
    mpv_handle* handle = &fake;
    bool playing = true, awaitingStart = false;
    double startSeconds = 0, elapsed = 30, duration = 1800;
    std::vector<Range> cacheRanges;
    double position() const { return startSeconds + elapsed; }
    bool isPlaying() const { return playing; }
''' + method("    bool seekTo(double seconds)") + "\n" + method("    void refreshCache()") + r'''
};

struct NVGcontext {};
struct Style {};
struct FrameContext {};
struct Color {};
struct DrawRect { float x, y, w, h; };
static std::vector<DrawRect> rectangles;
static int redraws = 0;
Color nvgRGB(int, int, int) { return {}; }
void nvgBeginPath(NVGcontext*) {}
void nvgRect(NVGcontext*, float x, float y, float w, float h) { rectangles.push_back({x,y,w,h}); }
void nvgFillColor(NVGcontext*, Color) {}
void nvgFill(NVGcontext*) {}
struct Box {
    virtual ~Box() = default;
    virtual void draw(NVGcontext*, float, float, float, float, Style, FrameContext*) {}
    Color a(Color c) { return c; }
};
struct Application {
    struct Theme { Color getColor(const char*) { return {}; } };
    static Theme getTheme() { return {}; }
    static void requestRedraw() { ++redraws; }
};
''' + timeline + r'''

static bool close(double a, double b) { return std::abs(a-b) < .001; }
static std::map<std::string, std::string> options;
static void setOption(const char* key, const char* value) { options[key] = value; }
static void configure() {
''' + settings + r'''
}
int main() {
    configure();
    assert(options.at("cache") == "yes" && options.at("cache-on-disk") == "no");
    assert(options.at("cache-secs") == "120" && options.at("demuxer-seekable-cache") == "yes");
    assert(options.at("demuxer-max-bytes") == "128MiB" && options.at("demuxer-max-back-bytes") == "128MiB");
    assert(options.at("demuxer-donate-buffer") == "no");

    auto ranges = video_cache::readRanges(fixture.state, 600);
    assert((ranges == std::vector<Range>{{600,720}}));
    assert(video_cache::readRanges(mpv_node{}, 0).empty());
    fixture.set(20,10); assert(video_cache::readRanges(fixture.state, 0).empty());
    fixture.set(0,std::numeric_limits<double>::infinity());
    assert(video_cache::readRanges(fixture.state, 0).empty());
    fixture.set(std::numeric_limits<double>::quiet_NaN(),120);
    assert(video_cache::readRanges(fixture.state, 0).empty());
    fixture.set(0,120);
    fixture.endpoints[0].format = MPV_FORMAT_STRING;
    assert(video_cache::readRanges(fixture.state, 0).empty());
    fixture.endpoints[0].format = MPV_FORMAT_DOUBLE;
    ranges = video_cache::window({{0,900}}, 300, 1800);
    assert((ranges == std::vector<Range>{{180,420}}));
    assert((video_cache::window({{0,900}}, 20, 100) == std::vector<Range>{{0,100}}));
    assert(video_cache::window({{0,900}}, std::numeric_limits<double>::quiet_NaN(), 100).empty());
    ranges = video_cache::window({{0,250},{280,500}}, 300, 1800);
    assert(video_cache::contains(ranges, 200) && !video_cache::contains(ranges, 270));
    assert(!video_cache::contains(ranges, 420) && !video_cache::contains(ranges, 179));
    assert(!video_cache::contains(ranges, std::numeric_limits<double>::quiet_NaN()));

    // Progressive cached seeks work without native seekability; target clock
    // changes after server restart while reported/UI positions remain absolute.
    Player p;
    assert(p.seekTo(60) && fake.target == 60 && fake.frees == 1);
    p.startSeconds = 600;
    assert(p.seekTo(650) && fake.target == 50);
    fake.subtitleDelay = 2;
    assert(!p.seekTo(601) && p.seekTo(603));
    fake.subtitleDelay = 0;
    const int before = fake.commands;
    assert(!p.seekTo(500) && !p.seekTo(730) && fake.commands == before);
    p.elapsed = 160; fixture.set(0,400);
    assert(!p.seekTo(620)); // Outside the two-minute window even if still resident.
    assert(p.seekTo(650) && fake.target == 50); // Backward cached seek.
    p.playing = false;
    assert(!p.seekTo(650));
    p.playing = true; p.awaitingStart = true;
    assert(!p.seekTo(650) && p.cacheRanges.empty()); // No previous-file cache reuse.
    p.awaitingStart = false; fake.propertyFails = true;
    assert(!p.seekTo(650) && p.cacheRanges.empty());
    fake.propertyFails = false;
    fixture.set(0,20);
    assert(!p.seekTo(650)); // Fresh properties override a stale timeline range.
    p.current.seekable = true; fake.nativeSeekable = true; p.startSeconds = 0;
    assert(p.seekTo(1200) && fake.target == 1200); // Direct Play cache miss uses native I/O.
    fake.nativeSeekable = false;
    assert(!p.seekTo(1200));
    p.current.seekable = false; p.elapsed = 10; fake.commandResult = MPV_ERROR_COMMAND;
    assert(!p.seekTo(15)); // Queue errors allow App::seekVideo's server fallback.
    assert(!p.seekTo(-1) && !p.seekTo(std::numeric_limits<double>::quiet_NaN()));

    // The actual draw path keeps past-cache bars visible separately from
    // played progress, draws disjoint segments and clips to the media length.
    PlaybackTimeline timeline;
    timeline.update(100, 50, {{10,30},{60,120}});
    timeline.draw(nullptr, 10, 20, 200, 8, {}, nullptr);
    assert(rectangles.size() == 4 && redraws == 1);
    assert(close(rectangles[0].x,30) && close(rectangles[0].w,40) && close(rectangles[0].h,4));
    assert(close(rectangles[1].x,130) && close(rectangles[1].w,80));
    assert(close(rectangles[2].w,100) && rectangles[2].y > rectangles[0].y);
    assert(close(rectangles[3].x,109) && close(rectangles[3].h,8));
    rectangles.clear(); timeline.update(0, 0, {}); timeline.draw(nullptr,0,0,200,8,{},nullptr);
    assert(rectangles.empty());
    std::cout << "PASS: RAM budgets, ranges/gaps, progressive offsets, cache misses/reloads, native fallback and timeline geometry\n";
}
'''

include = []
sdk_headers = Path("/opt/devkitpro/portlibs/switch/include")
if sdk_headers.exists():
    include = ["-I" + str(sdk_headers)]
with tempfile.TemporaryDirectory() as temp:
    cpp = Path(temp) / "cache.cpp"
    exe = Path(temp) / "cache"
    cpp.write_text(program)
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-I" + str(root / "source"), *include, str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
