#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise actual App autoplay and offline reload methods with host fakes.

Only the clock is substituted inside the extracted methods. Dialog button
dismissal intentionally does NOT fire its close callback, matching Aurore.
"""
import os
from pathlib import Path
import re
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
#include <cassert>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
struct TestClock {
 static inline std::chrono::steady_clock::time_point time{};
 static auto now(){return time;}
};
std::string operator""_i18n(const char* s,std::size_t n){return {s,n};}
template<class...T> std::string getStr(const char* key,T...){return key;}
std::string localizeError(const char* s){return s;}
namespace diagnostics {template<class...T> void log(T...) {}}
struct Dialog {
 static inline std::vector<std::unique_ptr<Dialog>> owned;
 static inline int opened=0;
 static inline bool defer=false;
 bool alive=true,dismissOnButtonClick=true,cancelable=true;
 std::vector<std::function<void()>> buttons;
 std::function<void()> closeCallback, pendingClose;
 explicit Dialog(std::string){owned.emplace_back(this);}
 void addButton(std::string,std::function<void()> cb){buttons.push_back(std::move(cb));}
 void setCloseCallback(std::function<void()> cb){closeCallback=std::move(cb);}
 void setDismissOnButtonClick(bool value){dismissOnButtonClick=value;}
 void setCancelable(bool value){cancelable=value;}
 void open(){assert(alive);++opened;}
 void setText(std::string){assert(alive);}
 void close(std::function<void()> cb={}){assert(alive);alive=false;if(defer)pendingClose=std::move(cb);else if(cb)cb();}
 void click(std::size_t index){assert(alive);auto cb=buttons.at(index);if(dismissOnButtonClick)close(cb);else cb();}
 void cancelBack(){assert(alive);if(cancelable)close(closeCallback);}
 void cancelBackdrop(){cancelBack();}
 void finishClose(){assert(pendingClose);auto cb=std::exchange(pendingClose,{});cb();}
};
namespace jellyfin {
 struct Error:std::runtime_error {using std::runtime_error::runtime_error;long status=0;};
 struct Item {std::string id;};
 struct Session {};
 struct VideoOptions {double startSeconds=0;std::optional<int> subtitleIndex;};
 struct VideoSource {std::string url,authorization;std::optional<int> subtitleIndex;};
 struct MediaVersion {};
 int negotiations=0;
 VideoSource videoSource(Session,Item,const MediaVersion*,std::string,std::string,VideoOptions){++negotiations;return {"https://server/video","auth",{}};}
}
struct Video {
 bool result=true,paused=false,local=false;double target=0;int reloads=0;
 std::string url,authorization;
 bool reload(std::string u,std::string a,double p,bool pause,bool direct=false){
  ++reloads;url=std::move(u);authorization=std::move(a);target=p;paused=pause;local=direct;return result;
 }
 double position(){return 5;}
};
struct App {
 enum class Screen{Video,Details,Music};Screen screen=Screen::Video;
 struct Prefs{bool autoplay=false;int episodeLimit=0;std::string audio,subtitles;} preferences;
 Dialog* autoplayDialog=nullptr;
 std::chrono::steady_clock::time_point autoplayAt;
 bool autoplayHandled=false,continuingEpisodes=false,playEpisodeOnReady=false;
 unsigned autoplayGeneration=0;
 int episodesPlayed=0,requestedSubtitle=8,openedTitles=0,finished=0;
 std::optional<jellyfin::Item> nextEpisode;
 std::string offlineName;
 struct Job{bool active=false;bool valid(){return active;}} job;
 std::optional<jellyfin::VideoSource> videoStream;
 jellyfin::Session session;jellyfin::Item selected;
 jellyfin::VideoOptions videoOptions;
 bool videoReported=true,videoFinished=true,videoStartPaused=false;
 Video* video=nullptr;
 void finishVideo(std::optional<double> = {}){++finished;videoFinished=true;}
 void openTitle(const jellyfin::Item&){++openedTitles;job.active=true;nextEpisode.reset();}
 const jellyfin::MediaVersion* currentVideoVersion(){return nullptr;}
'''

SUFFIX = r'''
};
void ready(App& app){app.preferences.autoplay=true;app.nextEpisode=jellyfin::Item{"next"};}
int main(){
 using namespace std::chrono_literals;
 App disabled;disabled.nextEpisode=jellyfin::Item{"next"};disabled.startAutoplay();
 assert(!disabled.autoplayDialog&&disabled.autoplayHandled&&disabled.episodesPlayed==1);
 App missing;missing.preferences.autoplay=true;missing.startAutoplay();assert(!missing.autoplayDialog);
 App offline;ready(offline);offline.offlineName="download.mp4";offline.startAutoplay();assert(!offline.autoplayDialog);
 App capped;ready(capped);capped.preferences.episodeLimit=1;capped.startAutoplay();assert(!capped.autoplayDialog);
 App second;ready(second);second.preferences.episodeLimit=2;second.startAutoplay();assert(second.autoplayDialog);
 second.autoplayDialog->click(0);assert(!second.autoplayDialog);
 second.autoplayHandled=false;second.startAutoplay();assert(!second.autoplayDialog&&second.episodesPlayed==2);

 App cancel;ready(cancel);const int initial=Dialog::opened;cancel.startAutoplay();auto* first=cancel.autoplayDialog;
 assert(first&&Dialog::opened==initial+1);cancel.startAutoplay();assert(cancel.autoplayDialog==first&&Dialog::opened==initial+1);
 first->click(0);assert(!cancel.autoplayDialog&&cancel.openedTitles==0);
 TestClock::time+=20s;cancel.tickAutoplay();cancel.startAutoplay();assert(cancel.openedTitles==0&&!cancel.autoplayDialog);
 App back;ready(back);back.startAutoplay();auto* backDialog=back.autoplayDialog;
 assert(!backDialog->cancelable);backDialog->cancelBack();backDialog->cancelBackdrop();
 assert(back.autoplayDialog==backDialog&&backDialog->alive);back.tickAutoplay();assert(back.openedTitles==0);
 backDialog->click(0);assert(!back.autoplayDialog&&!backDialog->alive);

 App deadline;ready(deadline);deadline.startAutoplay();auto* expired=deadline.autoplayDialog;
 TestClock::time=deadline.autoplayAt-5s;deadline.tickAutoplay();assert(deadline.autoplayDialog==expired&&deadline.openedTitles==0);
 TestClock::time=deadline.autoplayAt-1ms;deadline.tickAutoplay();assert(deadline.autoplayDialog==expired&&deadline.openedTitles==0);
 Dialog::defer=true;TestClock::time=deadline.autoplayAt;deadline.tickAutoplay();
 assert(!deadline.autoplayDialog&&deadline.openedTitles==0);deadline.tickAutoplay();deadline.tickAutoplay();
 expired->finishClose();assert(deadline.openedTitles==1&&deadline.playEpisodeOnReady&&deadline.continuingEpisodes);
 deadline.tickAutoplay();assert(deadline.openedTitles==1);Dialog::defer=false;

 // Remote Stop and PlayNow invalidate an already queued deadline callback.
 Dialog::defer=true;
 App stopped;ready(stopped);stopped.startAutoplay();auto* stopDialog=stopped.autoplayDialog;
 TestClock::time=stopped.autoplayAt;stopped.tickAutoplay();stopped.cancelAutoplay();stopped.screen=App::Screen::Details;
 stopDialog->finishClose();assert(stopped.openedTitles==0&&!stopped.autoplayDialog);
 App replaced;ready(replaced);replaced.startAutoplay();auto* oldDialog=replaced.autoplayDialog;
 TestClock::time=replaced.autoplayAt;replaced.tickAutoplay();replaced.cancelAutoplay();
 replaced.autoplayHandled=false;replaced.startAutoplay();auto* newDialog=replaced.autoplayDialog;
 assert(newDialog&&newDialog!=oldDialog);
 oldDialog->closeCallback();assert(replaced.autoplayDialog==newDialog); // stale Back callback cannot clear a newer prompt
 oldDialog->finishClose();assert(replaced.openedTitles==0&&replaced.autoplayDialog==newDialog);
 replaced.cancelAutoplay();assert(!replaced.autoplayDialog&&!newDialog->alive);
 App left;ready(left);left.startAutoplay();auto* leftDialog=left.autoplayDialog;
 TestClock::time=left.autoplayAt;left.tickAutoplay();left.screen=App::Screen::Music;
 leftDialog->finishClose();assert(left.openedTitles==0);Dialog::defer=false;

 // Buttons run synchronously before their explicit close animation, so the
 // countdown cannot close a dialog again while its button fade is pending.
 Dialog::defer=true;
 App fadingCancel;ready(fadingCancel);fadingCancel.startAutoplay();auto* cancelFade=fadingCancel.autoplayDialog;
 assert(!cancelFade->dismissOnButtonClick);cancelFade->click(0);
 TestClock::time=fadingCancel.autoplayAt+1s;fadingCancel.tickAutoplay();
 assert(!fadingCancel.autoplayDialog&&!cancelFade->alive&&fadingCancel.openedTitles==0);
 App fadingNext;ready(fadingNext);fadingNext.startAutoplay();auto* nextFade=fadingNext.autoplayDialog;
 nextFade->click(1);assert(!fadingNext.autoplayDialog&&fadingNext.openedTitles==0);
 TestClock::time=fadingNext.autoplayAt+1s;fadingNext.tickAutoplay();nextFade->finishClose();
 assert(fadingNext.openedTitles==1);fadingNext.tickAutoplay();assert(fadingNext.openedTitles==1);
 App replacedNext;ready(replacedNext);replacedNext.startAutoplay();auto* staleNext=replacedNext.autoplayDialog;
 staleNext->click(1);replacedNext.cancelAutoplay();staleNext->finishClose();assert(replacedNext.openedTitles==0);
 Dialog::defer=false;

 App button;ready(button);button.startAutoplay();button.autoplayDialog->click(1);
 assert(!button.autoplayDialog&&button.openedTitles==1);button.tickAutoplay();assert(button.openedTitles==1);
 App manual;manual.nextEpisode=jellyfin::Item{"next"};manual.preferences.episodeLimit=1;manual.episodesPlayed=10;
 manual.advanceEpisode();assert(manual.openedTitles==1&&manual.finished==1&&manual.requestedSubtitle==-1);
 manual.advanceEpisode();assert(manual.openedTitles==1); // metadata job already running
 App none;none.advanceEpisode();assert(none.openedTitles==0);

 App reload;Video player;reload.video=&player;reload.offlineName="download.mp4";
 reload.videoStream=jellyfin::VideoSource{"sdmc:/switch/jellyfin_nx/downloads/video.mp4","",{}};
 jellyfin::VideoOptions options;
 assert(reload.restartVideo(options,73,true));assert(jellyfin::negotiations==0&&player.reloads==1);
 assert(player.local&&player.paused&&player.target==73&&player.authorization.empty());
 assert(player.url==reload.videoStream->url&&reload.videoOptions.startSeconds==73&&!reload.videoFinished&&!reload.videoReported);
 assert(reload.restartVideo(options,19,false)&&!player.paused&&player.target==19&&jellyfin::negotiations==0);
 player.result=false;assert(!reload.restartVideo(options,20,true)&&jellyfin::negotiations==0);
 reload.video=nullptr;assert(!reload.restartVideo(options,20,true)&&jellyfin::negotiations==0);
 reload.video=&player;reload.videoStream.reset();assert(!reload.restartVideo(options,20,true)&&jellyfin::negotiations==0);
}
'''


def main():
    source = (ROOT / "source/main.cpp").read_text(encoding="utf-8")
    preferences = (ROOT / "source/preferences.hpp").read_text(encoding="utf-8")
    assert re.search(r"bool\s+autoplay\s*=\s*false\s*;", preferences), "Autoplay must default off"
    methods = "\n".join(method(source, signature) for signature in (
        "    void cancelAutoplay()", "    void startAutoplay()", "    void tickAutoplay()", "    void advanceEpisode()",
        "    bool restartVideo(jellyfin::VideoOptions options, double position, bool paused)",
    )).replace("std::chrono::steady_clock::now()", "TestClock::now()")
    with tempfile.TemporaryDirectory(prefix="jellyfin-autoplay-") as directory:
        work = Path(directory)
        program, binary = work / "probe.cpp", work / "probe"
        program.write_text(PREFIX + methods + SUFFIX, encoding="utf-8")
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror",
                        str(program), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print("Autoplay tests passed: opt-in, caps, cancel/lifetime, single deadline advance, manual next and offline reload.")


if __name__ == "__main__":
    main()
