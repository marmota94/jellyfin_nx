// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostic only: repeated progressive audio-track replacements on one player.
#include <aurore.hpp>
#include <switch.h>
#include <curl/curl.h>
#include <mpv/client.h>
#include <nlohmann/json.hpp>
#include <unistd.h>
#include <netinet/in.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include "jellyfin.hpp"
#include "video_player.hpp"

using namespace aurore;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
static FILE* output;
static Box* root;
static Label* heading;
static VideoPlayer* player;
static bool exiting;
static int failures;
static const char* mode = "startup";
static int change = -1;
extern "C" std::uint64_t jf_audio_pcm_callbacks();
extern "C" std::uint64_t jf_audio_pcm_nonzero();

static void require(bool condition, const char* text) {
    if (!condition) throw std::runtime_error(text);
}
static void record(Json row) {
    row["gapless"] = mode;
    row["change"] = change;
    if (row.contains("pass") && !row["pass"].get<bool>()) ++failures;
    const auto line = row.dump();
    if (output) { std::fprintf(output, "%s\n", line.c_str()); std::fflush(output); }
    std::printf("JF_AUDIO_SWITCH %s\n", line.c_str()); std::fflush(stdout);
}
static void pump() {
    if (player) player->tick();
    Application::requestRedraw();
    require(Application::mainLoop() && !exiting, "cancelled");
}
static mpv_handle* handle() {
    return player ? static_cast<mpv_handle*>(player->diagnosticHandle()) : nullptr;
}
static std::optional<double> number(const char* name) {
    double result = 0;
    if (!handle() || mpv_get_property(handle(), name, MPV_FORMAT_DOUBLE, &result) < 0 || !std::isfinite(result)) return {};
    return result;
}
static std::string text(const std::string& name) {
    if (!handle()) return {};
    char* value = mpv_get_property_string(handle(), name.c_str());
    const std::string result = value ? value : "";
    mpv_free(value);
    return result;
}
static void property(Json& target, const char* key, const char* name) {
    const auto value = number(name);
    target[key] = value ? Json(*value) : Json(nullptr);
}
static Json snapshot(const char* event) {
    Json row{{"event", event}, {"aid", text("aid")}, {"ao", text("current-ao")},
        {"mute", text("mute")}, {"pause", text("pause")}, {"buffering", text("paused-for-cache")},
        {"codec", text("audio-codec-name")}, {"player_failed", player && player->isFailed()}};
    property(row,"source_rate","audio-params/samplerate");
    property(row,"output_rate","audio-out-params/samplerate");
    property(row,"audio_pts","audio-pts"); property(row,"time_pos","time-pos");
    property(row,"avsync","avsync");
    Json tracks=Json::array(); int selected=0;
    const int count=static_cast<int>(std::clamp(number("track-list/count").value_or(0),0.0,128.0));
    for (int i=0;i<count;++i) {
        const auto base="track-list/"+std::to_string(i)+"/";
        if (text(base+"type")!="audio") continue;
        const bool active=text(base+"selected")=="yes";
        if(active) ++selected;
        tracks.push_back({{"id",text(base+"id")},{"ff_index",text(base+"ff-index")},
            {"selected",active},{"codec",text(base+"codec")}});
    }
    row["tracks"]=std::move(tracks); row["selected_audio"]=selected;
    // Only numeric astats output is recorded; no arbitrary server metadata.
    mpv_node metadata{}; Json rms=Json::object();
    if(handle() && mpv_get_property(handle(),"af-metadata/stats",MPV_FORMAT_NODE,&metadata)>=0) {
        if(metadata.format==MPV_FORMAT_NODE_MAP) {
            for(int i=0;i<metadata.u.list->num;++i) {
                const std::string_view key(metadata.u.list->keys[i]);
                const auto& value=metadata.u.list->values[i];
                if(!key.ends_with(".RMS_level") || value.format!=MPV_FORMAT_STRING || !value.u.string) continue;
                char* end=nullptr; const double parsed=std::strtod(value.u.string,&end);
                if(end==value.u.string || *end) continue;
                rms[std::string(key)] = std::isfinite(parsed) ? Json(parsed) : Json("-inf");
            }
        }
        mpv_free_node_contents(&metadata);
    }
    row["pcm_rms_db"]=std::move(rms);
    return row;
}
static bool waitPlaying(double timeout=20) {
    const auto began=Clock::now();
    do {
        pump();
        if(player && player->isFailed()) return false;
        if(player && player->isPlaying()) return true;
    } while(std::chrono::duration<double>(Clock::now()-began).count()<timeout);
    return false;
}
struct Window {
    bool healthy=false;
    bool silent=false;
    bool pcmObserved=false;
};
static Window observe(double seconds,const char* label) {
    const auto initialCallbacks=jf_audio_pcm_callbacks(), initialNonzero=jf_audio_pcm_nonzero();
    const auto firstTime=number("time-pos"), firstAudio=number("audio-pts");
    const auto began=Clock::now(); auto next=began;
    int rmsSamples=0; bool nonzero=false; Json last;
    do {
        pump();
        const auto now=Clock::now();
        if(now<next) continue;
        next=now+std::chrono::seconds(1);
        last=snapshot(label);
        const auto& rms=last["pcm_rms_db"];
        if(!rms.empty()) ++rmsSamples;
        for(const auto& value:rms)
            if(value.is_number() && value.get<double>()>-90) nonzero=true;
        record(last);
    } while(std::chrono::duration<double>(Clock::now()-began).count()<seconds && player && !player->isFailed());
    const auto finalTime=number("time-pos"), finalAudio=number("audio-pts");
    const bool timeMoving=firstTime && finalTime && *finalTime>*firstTime+seconds/2;
    const bool audioMoving=firstAudio && finalAudio && *finalAudio>*firstAudio+seconds/2;
    const bool sourceValid=number("audio-params/samplerate").value_or(0)>0;
    const bool outputValid=number("audio-out-params/samplerate").value_or(0)>0;
    const auto state=snapshot("window_end");
    const bool silent=rmsSamples>=3 && !nonzero;
    const auto callbackDelta=jf_audio_pcm_callbacks()-initialCallbacks;
    const auto nonzeroDelta=jf_audio_pcm_nonzero()-initialNonzero;
    const bool healthy=player && !player->isFailed() && sourceValid && outputValid && callbackDelta>0 &&
        state["selected_audio"]==1 && !text("current-ao").empty() && timeMoving && audioMoving && !silent;
    record({{"event","window"},{"label",label},{"source_valid",sourceValid},{"output_valid",outputValid},
        {"pcm_callbacks",callbackDelta},{"pcm_nonzero_callbacks",nonzeroDelta},
        {"time_advancing",timeMoving},{"audio_advancing",audioMoving},{"pcm_observed",rmsSamples>0},
        {"pcm_silent",silent},{"healthy",healthy}});
    return {healthy,silent,rmsSamples>0};
}
static void stopPlayer() {
    if(!player) return;
    auto* old=player;player=nullptr;old->stop();root->removeView(old);
}
static void runCase(const jellyfin::Session& session,const jellyfin::Item& item,
                    const jellyfin::MediaDetails& details,const jellyfin::MediaVersion& version,double cue,const char* gapless) {
    mode=gapless;change=-1;
    setenv("JF_AUDIO_GAPLESS",gapless,1);
    const std::string log=std::string("sdmc:/switch/jellyfin_nx/audio-switch-")+gapless+"-mpv.log";
    setenv("JF_AUDIO_LOG_FILE",log.c_str(),1);
    jellyfin::VideoOptions options;options.videoBitrate=jellyfin::VideoBitrateOriginal;
    options.clientSubtitlesOnly=true; options.startSeconds=cue;options.audioIndex=version.audio[0].index;
    auto source=jellyfin::videoSource(session,item,&version,"","off",options);
    require(!source.directPlay,"forced transcode unexpectedly direct");
    heading->setText(std::string("Audio switches / gapless ")+gapless+" / initial playback");
    player=new VideoPlayer(source.url,source.authorization,"Audio switch diagnostic","","off",cue,
        details.runtimeSeconds,{},false,false,false);
    player->setGrow(1);root->addView(player);
    record({{"event","case_start"},{"source_count",version.audio.size()},
        {"source_indexes",std::array<int,2>{version.audio[0].index,version.audio[1].index}},
        {"position",cue},{"forced_server_stream",!source.directPlay}});
    const bool started=waitPlaying();record(snapshot("initial_ready"));
    const auto report=[&](const jellyfin::VideoSource& stream,jellyfin::PlaybackEvent event,
                         double position,const jellyfin::VideoOptions& selection) {
        try {
            jellyfin::reportVideoPlayback(session,item,stream,event,position,player && player->isPaused(),selection);
            record({{"event","playback_report"},{"stopped",event==jellyfin::PlaybackEvent::Stop},{"ok",true}});
        } catch(const jellyfin::Error& error) {
            record({{"event","playback_report"},{"ok",false},{"status",error.status}});
        }
    };
    if(started)report(source,jellyfin::PlaybackEvent::Start,player->position(),options);
    // Preserve the production filter chain in this baseline A/B. Installing
    // astats would itself reinitialize filters and could conceal the defect.
    record({{"event","pcm_filter"},{"enabled",false},{"reason","unmodified_baseline_chain"}});
    const auto initial=started?observe(5,"initial"):Window{};
    record({{"event","initial"},{"pass",started && initial.healthy}});
    if(!started || !initial.healthy) {
        if(started)report(source,jellyfin::PlaybackEvent::Stop,player->position(),options);
        stopPlayer();return;
    }
    for(change=0;change<6;++change) {
        const int selected=version.audio[(change+1)%2].index;
        const double position=player->position(); const bool paused=player->isPaused();
        const auto previousSource=source;const auto previousOptions=options;
        options.audioIndex=selected;options.startSeconds=position;
        source=jellyfin::videoSource(session,item,&version,"","off",options);
        record(snapshot("before_switch"));
        heading->setText(std::string("Audio switches / gapless ")+gapless+" / "+std::to_string(change+1)+" of 6");
        const bool queued=player->reload(source.url,source.authorization,position,paused,false);
        // Match App::restartVideo: queue the replacement, then stop the OLD
        // playback ID. Otherwise this diagnostic would leave old encoders live.
        if(queued)report(previousSource,jellyfin::PlaybackEvent::Stop,position,previousOptions);
        record({{"event","switch_queued"},{"requested_stream_index",selected},{"position",position},
            {"paused",paused},{"queued",queued},{"forced_server_stream",!source.directPlay}});
        const bool ready=queued && waitPlaying();record(snapshot("after_switch_ready"));
        if(ready)report(source,jellyfin::PlaybackEvent::Start,player->position(),options);
        const auto window=ready?observe(5,"after_switch"):Window{};
        record({{"event","switch"},{"ready",ready},{"source_rate_valid",number("audio-params/samplerate").value_or(0)>0},
            {"pcm_observed",window.pcmObserved},{"pcm_silent",window.silent},{"pass",ready && window.healthy}});
        if(!ready || !window.healthy) {
            const char* command[]{"ao-reload",nullptr};
            const int result=handle()?mpv_command(handle(),command):MPV_ERROR_UNINITIALIZED;
            record({{"event","ao_reload"},{"result",result}});
            const auto recovered=observe(8,"ao_recovery");
            record({{"event","ao_recovery_result"},{"recovered",recovered.healthy}});
            break;
        }
    }
    if(player)report(source,jellyfin::PlaybackEvent::Stop,player->position(),options);
    stopPlayer();
    for(int i=0;i<4;++i) pump();
}

int main(int,char**) {
#ifndef DEBUG
    const int logging=__nxlink_host.s_addr?nxlinkStdio():-1;
#endif
    require(Application::init(),"UI initialization failed");
    Application::createWindow("Jellyfin NX audio switch diagnostic");Application::setGlobalQuit(true);
    require(curl_global_init(CURL_GLOBAL_DEFAULT)==CURLE_OK,"curl initialization failed");
    root=new Box(Axis::COLUMN);heading=new Label();heading->setText("Loading saved Jellyfin episode");root->addView(heading);
    Application::pushActivity(new Activity(root));
    const auto exitHook=Application::getExitEvent()->subscribe([] {
        exiting=true;if(player)player->stop();player=nullptr;
    });
    output=std::fopen("sdmc:/switch/jellyfin_nx/audio-switch-results.jsonl","w");
    try {
        require(output,"result file unavailable");
        record({{"event","start"},{"applet_type",appletGetAppletType()}});pump();
        const auto login=jellyfin::loadLogin();require(login.has_value(),"saved login unavailable");
        Json plan;std::ifstream("sdmc:/switch/jellyfin_nx/playback-test-plan.json")>>plan;
        require(plan.is_array() && !plan.empty(),"test plan unavailable");
        std::optional<jellyfin::Item> item; jellyfin::MediaDetails details;std::optional<jellyfin::MediaVersion> version;double cue=1;
        for(std::size_t i=0;i<std::min<std::size_t>(plan.size(),16) && !version;++i) {
            const auto& entry=plan[i];if(entry.value("type","")!="Episode")continue;
            jellyfin::Item candidate;candidate.id=entry.at("id");candidate.type="Episode";
            auto metadata=jellyfin::mediaDetails(login->session,candidate);
            for(auto& source:metadata.versions) {
                std::erase_if(source.audio,[](const auto& track){return track.index<0;});
                if(source.audio.size()<2)continue;
                version=source;item=candidate;
                cue=entry.value("subtitle_cue",1.0);
                if(!std::isfinite(cue) || cue<1)cue=1;
                if(metadata.runtimeSeconds>60)cue=std::min(cue,metadata.runtimeSeconds-55);
                details=std::move(metadata);break;
            }
            pump();
        }
        require(item && version,"no planned episode has two audio tracks");
        runCase(login->session,*item,details,*version,cue,"yes");
        runCase(login->session,*item,details,*version,cue,"no");
    } catch(const std::exception& error) {
        Json row{{"event","probe_error"},{"pass",false}};
        if(const auto* network=dynamic_cast<const jellyfin::Error*>(&error))row["status"]=network->status;
        else row["reason"]=std::string(error.what()).substr(0,160);
        record(row);stopPlayer();
    }
    record({{"event","complete"},{"failed",failures}});
    if(output){std::fclose(output);output=nullptr;}
    if(!exiting) {
        heading->setText("Complete: "+std::to_string(failures)+" failures. Press +, then open FTP.");
        while(Application::mainLoop()){}
    }
    Application::getExitEvent()->unsubscribe(exitHook);
    curl_global_cleanup();
#ifndef DEBUG
    if(logging>=0)close(logging);
#endif
    return failures?1:0;
}
