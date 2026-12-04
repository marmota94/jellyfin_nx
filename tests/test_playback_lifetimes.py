#!/usr/bin/env python3
"""Compile the actual App reporting/shutdown methods with small lifecycle fakes.

Run with host g++; ASan catches any post-destruction player access. Weak refs
measure completed-job retention, including the reporting exception path.
"""
from pathlib import Path
import subprocess
import tempfile
import sys

root = Path(__file__).resolve().parents[1]
source = (root / "source/main.cpp").read_text()


def method(signature):
    start = source.index(signature)
    opening = source.index("\n    {", start) + 5
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


methods = "\n".join(method(s) for s in (
    "    void prepareExit()", "    void wait()", "    void sendPlayback(", "    void finishVideo("))
player_source = (root / "source/video_player.cpp").read_text()
stream_source = player_source[player_source.index("struct StreamSource {"):player_source.index("struct StreamSlot {")]
loop_start = source.index("    auto beforeUiDestruction =")
loop_end = source.index("    diagnostics::log(\"app\", \"shutdown\");", loop_start)
loop = source[loop_start:loop_end]
program = r'''
#include <future>
#include <memory>
#include <optional>
#include <chrono>
#include <atomic>
#include <functional>
#include <vector>
#include <cassert>
#include <iostream>
#include <string_view>
''' + stream_source + r'''
namespace diagnostics { template<class... T> void log(T...) {} }
struct Payload {};
namespace jellyfin {
enum class PlaybackEvent {Start, Progress, Stop};
struct Error:std::exception { long status=0; };
int completed=0;
void reportVideoPlayback(std::shared_ptr<Payload>,int,int,PlaybackEvent,double,bool,int) {
 ++completed; if(completed%7==0) throw Error{};
}
}
struct Player {
 double position() const {return pos;} bool isPaused() const {return paused;} bool isEnded() const {return false;}
 void stop() {stopped=true;} double pos=10; bool paused=false,stopped=false;
};
struct Waiter {void wait() {}};
struct ClientState {static void setPosition(std::string,double,bool) {}};
struct Progress {bool cancelled=false;};
struct App {
 Player* video=nullptr; void* music=nullptr;
 std::unique_ptr<int> remote; std::string offlineName; unsigned autoplayGeneration=0; void* autoplayDialog=nullptr;
 std::shared_ptr<Payload> session;
 int selected=0,videoOptions=0; std::optional<int> videoStream=1;
 std::shared_future<void> playbackJob,subtitleJob,downloadJob,job,homeJob,autoUpdateJob;
 std::shared_ptr<Progress> downloadProgress=std::make_shared<Progress>();
 std::shared_ptr<std::atomic<bool>> detailsCancellation;
 Waiter posters;
 bool videoReported=true,videoFinished=false,refreshAfterPlayback=false;
 std::chrono::steady_clock::time_point nextPlaybackReport;
 void tick() {}
''' + methods + r'''
};
struct Event {
 std::function<void()> callback;
 int subscribe(std::function<void()> f) {callback=std::move(f);return 0;}
 void unsubscribe(int) {callback={};}
};
static Event exitEvent;
static Player* deleting;
struct Application {
 static Event* getExitEvent() {return &exitEvent;}
 static bool mainLoop() {
  exitEvent.callback();assert(deleting->stopped);delete deleting;deleting=nullptr;return false;
 }
};
int main() {
 assert(std::string_view(StreamSource("https://host/stream.mp4?x=.mkv","",1,true).demuxer())=="mp4");
 assert(std::string_view(StreamSource("https://host/stream.mkv?x=1","",1,true).demuxer())=="matroska");
 assert(std::string_view(StreamSource("https://host/stream.mp4","",1,false).demuxer())=="mp4");
 App app; app.video=new Player;
 std::vector<std::weak_ptr<Payload>> refs;
 for(int i=0;i<100;++i) {
  app.session=std::make_shared<Payload>();refs.push_back(app.session);
  app.sendPlayback(jellyfin::PlaybackEvent::Progress);app.playbackJob.wait();app.session.reset();
  unsigned alive=0;for(auto& p:refs) alive+=!p.expired();assert(alive<=1);
 }
 assert(jellyfin::completed==100);app.playbackJob={};
 for(auto& p:refs) assert(p.expired());
 app.session=std::make_shared<Payload>();deleting=app.video;
''' + loop + r'''
 assert(app.video==nullptr && !app.videoReported && !exitEvent.callback);
 std::cout<<"PASS: 100 ordered reports, error-path retention, and pre-destruction shutdown\n";
}
'''
with tempfile.TemporaryDirectory() as directory:
    cpp = Path(directory) / "lifetimes.cpp"
    exe = Path(directory) / "lifetimes"
    cpp.write_text(program)
    subprocess.run(["g++", "-std=c++23", "-pthread", "-no-pie", "-fsanitize=address,undefined", "-g",
                    str(cpp), "-o", str(exe)], check=True)
    # Keep sanitizer output bounded even if its signal handler itself fails.
    error_log = Path(directory) / "sanitizer.log"
    with error_log.open("w") as errors:
        try:
            subprocess.run([str(exe)], check=True, timeout=20, stderr=errors)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            errors.flush()
            with error_log.open("rb") as stream:
                stream.seek(max(0, error_log.stat().st_size - 8192))
                print(stream.read().decode(errors="replace"), file=sys.stderr)
            raise
