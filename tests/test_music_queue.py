#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compile actual queue/remote-control methods against deterministic SDL fakes.

This proves queue transitions and clock/transport state, not audio decoding or
device playback. No SDL or Switch SDK is needed; run with host C++23 compiler.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def method(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    end, depth = opening + 1, 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


PREFIX = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <vector>
namespace jellyfin {struct Item{std::string id;bool folder=false;};}
struct MusicPlayer {enum class RepeatMode{Off,All,One};static constexpr std::size_t MaximumQueueSize=512;};
namespace diagnostics {template<class...T> void log(T...) {}}
std::string operator""_i18n(const char* s,std::size_t n){return {s,n};}
bool mixPlaying=true,mixPaused=false;int seekResult=0,playResult=0;
int Mix_PlayingMusic(){return mixPlaying;}
int Mix_PlayMusic(void*,int){if(playResult)return playResult;mixPlaying=true;mixPaused=false;return 0;}
void Mix_PauseMusic(){mixPaused=true;}
void Mix_ResumeMusic(){mixPaused=false;}
void Mix_HaltMusic(){mixPlaying=false;}
int Mix_SetMusicPosition(double){return seekResult;}
struct Probe {
 std::vector<jellyfin::Item> queue{{"a"},{"b"},{"c"}};
 std::vector<std::size_t> order{0,1,2};
 std::size_t current=1,cursor=1;bool shuffled=false;
 MusicPlayer::RepeatMode repeat=MusicPlayer::RepeatMode::Off;
 std::atomic<bool> cancelled{false};std::mt19937 random{42};
 int starts=0;void startTrack(){++starts;} void updateQueue(){}
 struct Vis{std::atomic<bool> playing{true};} vis;Vis* visualizer=&vis;
 struct Label{void setText(const std::string&) {}} label;Label* status=&label;
 struct Job{bool available=true;bool valid(){return available;}} audioJob;
 void* music=this;bool ended=false,desiredPaused=false;
 double position=20,duration=100;std::optional<double> requestedPosition;
 double elapsed(){return position+(visualizer->playing?1:0);}
 void resetClock(double t){position=t;} void updateTransport(){} void updateLyrics(double){}
'''

SUFFIX = r'''
};
int main(){
 using R=MusicPlayer::RepeatMode;
 Probe p;
 assert(p.appendTracks({{"x"},{"y"}},true));assert(p.current==1&&p.cursor==1);
 assert(p.queue[2].id=="x"&&p.queue[3].id=="y");assert((p.order==std::vector<std::size_t>{0,1,2,3,4}));
 assert(p.moveTrack(1)&&p.queue[p.current].id=="x");
 p.setShuffle(true);const auto currentId=p.queue[p.current].id;
 assert(p.appendTracks({{"n"}},true));assert(p.queue[p.current].id==currentId);
 assert(p.queue[p.order[p.cursor+1]].id=="n");
 assert(p.appendTracks({{"last"}},false));assert(p.queue[p.order.back()].id=="last");
 auto sorted=p.order;std::sort(sorted.begin(),sorted.end());for(std::size_t i=0;i<sorted.size();++i)assert(sorted[i]==i);
 auto before=p.queue.size();assert(!p.appendTracks(std::vector<jellyfin::Item>(512,{"over"}),false));assert(p.queue.size()==before);
 assert(!p.appendTracks({{"",false}},true));assert(!p.appendTracks({{"folder",true}},true));
 assert(p.appendTracks({},false)&&p.queue.size()==before);
 p.setPaused(true);assert(p.desiredPaused&&!p.vis.playing&&mixPaused&&p.position==21);
 p.setPaused(true);assert(p.position==21); // repeated remote pause is idempotent
 assert(p.seekTo(42)&&p.position==42&&mixPaused&&!p.vis.playing);
 p.setPaused(false);assert(!p.desiredPaused&&p.vis.playing&&!mixPaused);
 assert(p.seekTo(1000)&&p.position==99.9&&p.vis.playing&&!mixPaused);
 seekResult=-1;assert(!p.seekTo(5)&&p.vis.playing&&!mixPaused&&p.position==99.9);seekResult=0;
 assert(!p.seekTo(std::numeric_limits<double>::quiet_NaN()));
 assert(p.seekTo(-5)&&p.position==0);
 p.music=nullptr;assert(p.seekTo(12)&&p.requestedPosition==12);p.setPaused(true);assert(p.desiredPaused);
 p.audioJob.available=false;assert(!p.seekTo(20));p.audioJob.available=true;
 p.music=&p;p.ended=true;p.vis.playing=false;mixPlaying=false;assert(p.seekTo(15)&&!p.ended&&mixPaused&&!p.vis.playing);
 p.ended=true;mixPlaying=false;playResult=-1;assert(!p.seekTo(4)&&p.ended&&!p.vis.playing);playResult=0;
 p.setPaused(false);assert(!p.ended&&p.vis.playing&&!mixPaused&&p.position==0);
 p.cancelled=true;assert(!p.seekTo(1)&&!p.appendTracks({{"no"}},false));

 Probe order;
 assert(order.moveTrack(1)&&order.current==2);assert(!order.moveTrack(1,true));
 order.repeat=R::One;auto starts=order.starts;assert(order.moveTrack(1,true)&&order.current==2&&order.starts==starts+1);
 assert(!order.moveTrack(1));order.repeat=R::All;assert(order.moveTrack(1,true)&&order.current==0);
 assert(order.moveTrack(-1)&&order.current==2);
 order.setShuffle(true);assert(order.current==2&&order.cursor==0&&order.order[0]==2);
 order.repeat=R::Off;assert(!order.moveTrack(-1));
 assert(order.moveTrack(1));assert(order.moveTrack(1));assert(!order.moveTrack(1,true));
 order.setShuffle(false);assert(order.cursor==order.current);assert((order.order==std::vector<std::size_t>{0,1,2}));
 order.cancelled=true;assert(!order.moveTrack(1));
 Probe one;one.queue={{"only"}};one.order={0};one.current=one.cursor=0;one.setShuffle(true);
 assert(!one.moveTrack(1));one.repeat=R::All;assert(one.moveTrack(1,true)&&one.current==0);
}
'''


def main():
    source = (ROOT / "source/music_player.cpp").read_text(encoding="utf-8")
    methods = "\n".join(method(source, signature) for signature in (
        "    void setShuffle(bool enabled)",
        "    bool moveTrack(int direction, bool automatic = false)",
        "    bool appendTracks(std::vector<jellyfin::Item> tracks, bool playNext)",
        "    void setPaused(bool paused)",
        "    bool seekTo(double target)",
    ))
    with tempfile.TemporaryDirectory(prefix="jellyfin-music-queue-") as directory:
        work = Path(directory)
        program, binary = work / "probe.cpp", work / "probe"
        program.write_text(PREFIX + methods + SUFFIX, encoding="utf-8")
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror",
                        str(program), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print("Music queue tests passed: shuffle/repeat, insertion, bounds, remote transport, seeks and failures.")


if __name__ == "__main__":
    main()
