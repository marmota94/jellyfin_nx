// SPDX-License-Identifier: GPL-3.0-or-later
// Exercises the production HTTPS stream callbacks and VideoPlayer lifecycle.
#include <aurore.hpp>
#include <switch.h>
#include <curl/curl.h>
#include <mpv/client.h>
#include <nanovg/dk_renderer.hpp>
#include <nlohmann/json.hpp>
#include <malloc.h>
#include <unistd.h>
#include <netinet/in.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <vector>
#include <algorithm>
#include <optional>
#include <string>
#include <stdexcept>
#include "video_player.hpp"
#include "video_deko.hpp"
#include "jellyfin.hpp"
#include "diagnostics.hpp"

using namespace aurore;
using Json=nlohmann::json;
using Clock=std::chrono::steady_clock;
static FILE* output;
static VideoPlayer* playing;
static Box* root;
static Label* heading;
static int failures;
static const char* phase="startup";
static int currentCycle=-1;
static bool exiting;
extern "C" void jf_memory_trace_baseline();
extern "C" void jf_memory_trace_report(FILE*);
static void require(bool value,const char* reason) { if(!value) throw std::runtime_error(reason); }
static void record(Json row) {
    if(row.contains("pass") && !row["pass"].get<bool>()) ++failures;
    const auto line=row.dump();
    std::fprintf(output,"%s\n",line.c_str());std::fflush(output);
    std::printf("JF_MEMORY %s\n",line.c_str());std::fflush(stdout);
}
static void pump() {
    if(playing) { playing->tick(); require(!playing->isFailed(),"player failed"); }
    Application::requestRedraw(); require(Application::mainLoop(),"cancelled");
}
template<class F> static void until(F predicate,double timeout=20) {
    const auto start=Clock::now();
    do { pump(); if(predicate()) return; } while(std::chrono::duration<double>(Clock::now()-start).count()<timeout);
    throw std::runtime_error("operation timed out");
}
static nvg::DkRenderer& renderer() {
    return *static_cast<DKNVGcontext*>(nvgInternalParams(Application::getNVGContext())->userPtr)->renderer;
}
static Json memory(const char* event,int cycle) {
    const auto heap=mallinfo();u64 used=0;
    require(R_SUCCEEDED(svcGetInfo(&used,InfoType_UsedMemorySize,CUR_PROCESS_HANDLE,0)),"memory query failed");
    return {{"event",event},{"cycle",cycle},{"heap_used",heap.uordblks},{"heap_arena",heap.arena},
        {"process_used",used},{"textures",renderer().RegisteredTextureCount()},
        {"deferred_textures",renderer().DeferredTextureCount()},{"live_imports",VideoDeko::liveImports()}};
}

static void constructionFailures() {
    for(int slot=0;slot<3;++slot) {
        const auto before=renderer().RegisteredTextureCount();
        auto* image=new Image();root->addView(image);
        VideoDeko::failConstructionAfterSlot(slot);
        bool injected=false;
        try { VideoDeko surface(*image,64,64); }
        catch(const std::runtime_error& error) { injected=std::string(error.what())=="injected construction failure"; }
        VideoDeko::failConstructionAfterSlot(-1);
        root->removeView(image);
        for(int i=0;i<5;++i) pump();
        record({{"event","construction_rollback"},{"slot",slot},{"pass",injected &&
            renderer().RegisteredTextureCount()==before && VideoDeko::liveImports()==0}});
    }
}

static void stress() {
    auto login=jellyfin::loadLogin(); require(login.has_value(),"saved login unavailable");
    Json plan;std::ifstream("sdmc:/switch/jellyfin_nx/playback-test-plan.json")>>plan;
    require(plan.is_array() && plan.size()>=2,"test plan unavailable");
    std::vector<size_t> retained;
    std::optional<size_t> cleanTextures;
    for(int cycle=0;cycle<12;++cycle) {
        currentCycle=cycle;phase="metadata";
        heading->setText("Memory stress: cycle "+std::to_string(cycle+1)+" / 12");
        {
        const auto& entry=plan.at(cycle%2);
        jellyfin::Item item;item.id=entry.at("id");item.type=entry.at("type");
        auto details=jellyfin::mediaDetails(login->session,item);
        require(!details.versions.empty(),"no media version");
        const auto& version=details.versions.front();
        jellyfin::VideoOptions options;options.videoBitrate=jellyfin::VideoBitrateOriginal;
        options.clientSubtitlesOnly=true;options.separateSubtitle=true;
        options.subtitleIndex=entry.at("subtitle_index").get<int>();
        const double cue=entry.at("subtitle_cue").get<double>();options.startSeconds=cue;
        const auto subtitles=jellyfin::textSubtitle(login->session,item,version,*options.subtitleIndex);
        require(!subtitles.empty(),"no subtitle text");
        auto source=jellyfin::negotiateVideoSource(login->session,item,&version,"","off",options);
        phase="initial_playback";
        playing=new VideoPlayer(source.url,source.authorization,"Jellyfin memory stress","","off",
            cue,details.runtimeSeconds,{},false,false,source.directPlay);
        playing->setGrow(1);root->addView(playing);
        until([&]{return playing->isPlaying() && playing->position()>cue+.5;});
        require(playing->setExternalSubtitle(subtitles),"subtitle apply failed");
        int nativeSeeks=0, serverSeeks=0;
        for(int reload=0;reload<3;++reload) {
            for(double target:{cue+7, cue+1}) {
                phase=target>cue+2?"seek_forward":"seek_backward";
                options.startSeconds=target;
                bool native=source.directPlay && playing->seekTo(target);
                if(native) ++nativeSeeks; else ++serverSeeks;
                if(!native) {
                    source=jellyfin::negotiateVideoSource(login->session,item,&version,"","off",options);
                    require(playing->reload(source.url,source.authorization,target,false,source.directPlay),"seek reload failed");
                }
                until([&]{return playing->isPlaying() && playing->position()>=target+.3 && playing->position()<target+5;});
            }
            require(playing->clearExternalSubtitle(),"subtitle clear failed");
            require(playing->setExternalSubtitle(subtitles),"subtitle restore failed");
            options.startSeconds=cue;
            phase="reload";
            source=jellyfin::negotiateVideoSource(login->session,item,&version,"","off",options);
            require(playing->reload(source.url,source.authorization,cue,false,source.directPlay),"reload failed");
            until([&]{return playing->isPlaying() && playing->position()>cue+.3 && playing->position()<cue+5;});
            require(playing->setExternalSubtitle(subtitles),"subtitle reload failed");
        }
        auto active=memory("active",cycle);active["direct_play"]=source.directPlay;
        active["native_seeks"]=nativeSeeks;active["server_seek_reloads"]=serverSeeks;
        active["explicit_reloads"]=3;active["subtitle_toggle_pairs"]=3;record(active);
        playing->stop();auto* old=playing;playing=nullptr;root->removeView(old);
        }
        for(int i=0;i<8;++i) pump();
        auto clean=memory("after_cleanup",cycle);
        if(cycle==1) cleanTextures=renderer().RegisteredTextureCount();
        clean["pass"]=VideoDeko::liveImports()==0 &&
            (!cleanTextures || renderer().RegisteredTextureCount()==*cleanTextures);
        record(clean);
        if(cycle>=2) retained.push_back(clean["heap_used"].get<size_t>());
        if(cycle==2) jf_memory_trace_baseline();
    }
    // Allocator arenas may retain freed pages: assess live heap, not arena size.
    const auto delta=static_cast<long long>(retained.back())-static_cast<long long>(retained.front());
    jf_memory_trace_report(stdout);
    double sx=0,sy=0,sxx=0,sxy=0;
    for(size_t i=0;i<retained.size();++i) {sx+=i;sy+=retained[i];sxx+=i*i;sxy+=i*double(retained[i]);}
    const double n=retained.size(),slope=(n*sxy-sx*sy)/(n*sxx-sx*sx);
    record({{"event","heap_growth"},{"measured_cycles",retained.size()},
        {"retained_delta_bytes",delta},{"slope_bytes_per_cycle",slope},
        {"tolerance_bytes",2*1024*1024},{"slope_tolerance_bytes",4096},
        {"pass",delta<=2*1024*1024 && slope<=4096}});
}

static void isolate() {
    for(const char* group:{"renderer","mpv_core","player_without_media","network"}) {
        phase=group;heading->setText(std::string("Memory isolation: ")+group);
        for(int cycle=0;cycle<8;++cycle) {
            currentCycle=cycle;
            {
                if(std::string_view(group)=="renderer") {
                    auto* image=new Image();root->addView(image);
                    { VideoDeko surface(*image,64,64);auto& t=surface.target();
                      require(t.begin(t.user,nullptr)>=0 && t.end(t.user)>=0,"isolation rendering failed");pump(); }
                    root->removeView(image);
                } else if(std::string_view(group)=="mpv_core") {
                    auto* core=mpv_create();require(core,"core allocation failed");
                    mpv_set_option_string(core,"config","no");
                    const int initialized=mpv_initialize(core);mpv_terminate_destroy(core);
                    require(initialized>=0,"core initialization failed");
                } else if(std::string_view(group)=="player_without_media") {
                    // No valid network route: isolate production UI/core setup
                    // and teardown without downloading or decoding any media.
                    auto* player=new VideoPlayer("","","Memory isolation","","off");
                    root->addView(player);pump();player->stop();root->removeView(player);
                } else {
                    auto login=jellyfin::loadLogin();require(login.has_value(),"login unavailable");
                    Json plan;std::ifstream("sdmc:/switch/jellyfin_nx/playback-test-plan.json")>>plan;
                    const auto& entry=plan.at(cycle%2);jellyfin::Item item;
                    item.id=entry.at("id");item.type=entry.at("type");
                    auto details=jellyfin::mediaDetails(login->session,item);
                    require(!details.versions.empty(),"no version");
                    auto text=jellyfin::textSubtitle(login->session,item,details.versions.front(),entry.at("subtitle_index"));
                    require(!text.empty(),"no subtitles");
                }
            }
            for(int i=0;i<8;++i) pump();
            auto row=memory("isolation",cycle);row["group"]=group;record(row);
        }
    }
}

int main(int argc,char** argv) {
#ifndef DEBUG
    const int logging=__nxlink_host.s_addr?nxlinkStdio():-1;
#endif
    diagnostics::start("sdmc:/switch/jellyfin_nx");
    require(Application::init(),"UI initialization failed");
    Application::createWindow("Jellyfin NX memory stress");Application::setGlobalQuit(true);
    require(curl_global_init(CURL_GLOBAL_DEFAULT)==CURLE_OK,"curl initialization failed");
    root=new Box(Axis::COLUMN);heading=new Label();heading->setText("Constructor rollback tests");root->addView(heading);
    Application::pushActivity(new Activity(root));
    const auto exitHook=Application::getExitEvent()->subscribe([] {
        exiting=true;
        if(playing) playing->stop();
        playing=nullptr;
    });
    output=std::fopen("sdmc:/switch/jellyfin_nx/memory-test-results.jsonl","w");
    require(output,"result file unavailable");
    try {
        record({{"event","start"},{"applet_type",appletGetAppletType()}});
        pump();constructionFailures();
        if(argc>0 && std::string_view(argv[0]).find("memory_isolation")!=std::string_view::npos) isolate();
        else stress();
    } catch(const std::exception& error) {
        // Network errors may contain server details: record only a fixed event.
        Json row={{"event","stress_error"},{"phase",phase},{"cycle",currentCycle},{"pass",false}};
        if(const auto* network=dynamic_cast<const jellyfin::Error*>(&error)) row["status"]=network->status;
        else row["reason"]=std::string(error.what()).substr(0,160);
        record(row);
        if(playing) { playing->stop();auto* old=playing;playing=nullptr;root->removeView(old); }
    }
    record({{"event","complete"},{"failed",failures}});std::fclose(output);
    if(!exiting) {
        heading->setText("Complete: "+std::to_string(failures)+" failures. Press + and open FTP.");
        while(Application::mainLoop()) {}
    }
    Application::getExitEvent()->unsubscribe(exitHook);
    curl_global_cleanup();
#ifndef DEBUG
    if(logging>=0) close(logging);
#endif
    return failures?1:0;
}
