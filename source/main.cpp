// SPDX-License-Identifier: GPL-3.0-or-later

#include <aurore.hpp>
#include <aurore/cadran.hpp>
#include <curl/curl.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>

#include "jellyfin.hpp"
#include "diagnostics.hpp"
#include "localized_error.hpp"
#include "music_player.hpp"
#include "video_player.hpp"
#include "poster_gallery.hpp"
#include "preferences.hpp"
#include "download.hpp"
#include "client_state.hpp"
#include "local_remote.hpp"
#include "update.hpp"

namespace {
using namespace aurore;

#ifndef JELLYFIN_NX_VERSION
#define JELLYFIN_NX_VERSION "0.1.0"
#endif
constexpr char AppVersion[] = JELLYFIN_NX_VERSION;

std::string makeDeviceId()
{
    std::array<unsigned char, 16> bytes{};
#ifdef __SWITCH__
    randomGet(bytes.data(), bytes.size());
#else
    std::random_device random;
    for (auto& byte : bytes)
        byte = static_cast<unsigned char>(random());
#endif
    std::string id;
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : bytes) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    return id;
}

Label* label(Box* box, const std::string& text, float size = 20)
{
    auto* view = new Label();
    view->setFontSize(size);
    view->setText(text);
    box->addView(view);
    return view;
}

std::string itemKind(const jellyfin::Item& item)
{
    if (item.collection == "movies") return "app/movies"_i18n;
    if (item.collection == "tvshows") return "app/tv_series"_i18n;
    if (item.collection == "music") return "app/music"_i18n;
    if (item.collection == "musicvideos") return "app/music_videos"_i18n;
    if (item.collection == "livetv") return "app/live_tv"_i18n;
    if (item.collection == "playlists") return "app/playlists"_i18n;
    if (item.collection == "boxsets" || item.type == "BoxSet") return "app/collection"_i18n;
    if (item.collection == "homevideos") return "app/photos_videos"_i18n;
    if (item.type == "MusicAlbum") return "app/album"_i18n;
    if (item.type == "MusicArtist") return "app/artist"_i18n;
    if (item.type == "CollectionFolder" || item.type == "UserView" || item.type.empty()) return "app/library"_i18n;
    if (item.type == "Movie") return "app/movie"_i18n;
    if (item.type == "Episode") return "app/episode"_i18n;
    if (item.type == "Video") return "app/video"_i18n;
    if (item.type == "MusicVideo") return "app/music_video"_i18n;
    if (item.type == "Audio") return "app/track"_i18n;
    if (item.type == "Season") return "app/season"_i18n;
    if (item.type == "Series") return "app/series"_i18n;
    return item.type;
}

const char* libraryIcon(const jellyfin::Item& item)
{
    if (item.collection == "tvshows" || item.collection == "livetv" || item.name == "Live TV") return "tv";
    if (item.collection == "movies") return "file";
    if (item.collection == "music" || item.collection == "musicvideos") return "activity";
    if (item.collection == "playlists" || item.collection == "boxsets" || item.name == "Playlists") return "list";
    return "folder";
}

std::string fileSize(std::uint64_t bytes)
{
    constexpr std::array units{"B", "KiB", "MiB", "GiB", "TiB"};
    double amount = static_cast<double>(bytes);
    size_t unit = 0;
    while (amount >= 1024 && unit + 1 < units.size()) {
        amount /= 1024;
        ++unit;
    }
    char display[48];
    std::snprintf(display, sizeof(display), unit ? "%.1f %s" : "%.0f %s", amount, units[unit]);
    return display;
}

bool isVideo(const jellyfin::Item& item)
{
    return item.type == "Movie" || item.type == "Episode" || item.type == "Video" || item.type == "MusicVideo";
}

constexpr std::array languageCodes{"auto", "en-US", "es-419"};

enum class Screen { Login, Home, Browse, Details, Video, Music, Settings, About, Saver };
enum class Operation { Check, SignIn, Libraries, Browse, Details, ItemAction, ThemeSong, RemoveDownloads, CheckUpdate, StageUpdate, SignOut, PrepareVideo, RemotePlay, PrepareMusic };
enum class SettingsPage { Appearance, Dashboard, Libraries, Downloads, Player, Account, Updates };

std::vector<std::string> bitrateChoices()
{
    return {"video/quality_auto"_i18n, "video/quality_original"_i18n, "1 Mbps", "2.5 Mbps", "5 Mbps", "8 Mbps"};
}

constexpr std::pair<const char*, const char*> mediaLanguages[]{
    {"eng", "English"}, {"spa", "Español"}, {"por", "Português"}, {"fra", "Français"}, {"deu", "Deutsch"},
    {"ita", "Italiano"}, {"jpn", "日本語"}, {"kor", "한국어"}, {"zho", "中文"}, {"nld", "Nederlands"},
    {"pol", "Polski"}, {"rus", "Русский"}, {"ara", "العربية"}, {"hin", "हिन्दी"}, {"tur", "Türkçe"},
};

constexpr std::array operationNames{"check_connection", "sign_in", "libraries", "browse", "details", "item_action",
    "theme_song", "remove_downloads", "check_update", "stage_update", "sign_out", "prepare_video", "remote_play", "prepare_music"};
constexpr std::array screenNames{"login", "dashboard", "library", "details", "video", "music", "settings", "about", "screensaver"};

struct Reply {
    jellyfin::Session session;
    jellyfin::Page page;
    jellyfin::MediaDetails details;
    std::optional<jellyfin::MediaDetails> series;
    std::optional<jellyfin::Item> item;
    std::optional<jellyfin::Item> nextEpisode;
    std::optional<update::Release> release;
    std::optional<jellyfin::VideoSource> videoSource;
    std::vector<jellyfin::MediaSegment> segments;
    std::string textSubtitle;
    std::string error;
    long status = 0;
};

struct Folder {
    std::string id;
    std::string title;
    int start = 0;
    int unfilteredStart = 0;
    std::string query;
    jellyfin::Item owner;
    jellyfin::Sort sort = jellyfin::Sort::Default;
    std::optional<jellyfin::MediaDetails> series;
};

class App {
public:
    explicit App(bool networkReady, bool canInstallUpdate = false)
        : networkReady(networkReady), canInstallUpdate(canInstallUpdate)
    {
        applyLanguage();
        applyTheme();
        if (const char* token = std::getenv("JELLYFIN_NX_GITHUB_TOKEN"))
            githubToken = token;
        auto* content = new Box(Axis::COLUMN);
        body = new Box(Axis::COLUMN);
        body->setId("jellyfin-screen");
        body->setAccessibilityLabel("Jellyfin NX");
        body->setGrow(1);
        body->setPadding(28, 48, 22, 48);
        body->setGap(16);
        content->addView(body);

        frame = new AppletFrame(content);
        frame->setTitle("Jellyfin NX");
        frame->registerAction("app/back"_i18n, BUTTON_B, [this](View*) {
            back();
            return true;
        });
        frame->registerAction("app/previous_page"_i18n, BUTTON_LB, [this](View*) {
            turnPage(-1);
            return true;
        }, true);
        frame->registerAction("app/next_page"_i18n, BUTTON_RB, [this](View*) {
            turnPage(1);
            return true;
        }, true);
        frame->registerAction("video/next_episode"_i18n, BUTTON_RT, [this](View*) {
            advanceEpisode();
            return true;
        }, true);
        frame->registerAction(sidebarAction(), BUTTON_Y, [this](View*) {
            toggleSidebar();
            return true;
        });
        if (!networkReady) {
            message = "app/network_unavailable"_i18n;
            loginError = true;
        } else {
            try {
                if (auto login = jellyfin::loadLogin()) {
                    diagnostics::log("app", "saved_session_restored");
                    session = std::move(login->session);
                    server = session.server;
                    deviceId = session.deviceId;
                    username = std::move(login->username);
                    try { ClientState::remember({session, username}); } catch (const std::exception&) {}
                    screen = Screen::Home;
                    loadLibraries();
                }
            } catch (const jellyfin::Error& error) {
                diagnostics::log("app", "saved_session_failed", error.status);
                showLoginError(localizeError(error.what()), "server");
            }
        }
        render();
        Application::pushActivity(new Activity(frame));
    }

    void tick()
    {
        if (job.valid() && job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            complete(job.get());
        if (homeJob.valid() && homeJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            if (screen == Screen::Home && homeFocus.empty())
                if (auto* focus = Application::getCurrentFocus())
                    homeFocus = focus->getId();
            const bool current = homeToken == session.token && !homeRefreshPending;
            try {
                auto feed = homeJob.get();
                diagnostics::log("dashboard", "complete");
                if (current)
                    dashboard = std::move(feed);
            } catch (const std::exception&) {
                diagnostics::log("dashboard", "failed");
                if (current)
                    dashboardNotice = "app/shelves_failed"_i18n;
            }
            if (homeRefreshPending)
                loadDashboard();
            if (screen == Screen::Home)
                dirty = true;
        }
        if (refreshAfterPlayback && playbackJob.valid() &&
            playbackJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            refreshAfterPlayback = false;
            if (!session.token.empty())
                loadDashboard();
        }
        tickRemote();
        tickAutoplay();
        tickOfflineSync();
        tickUpdateCheck();
        tickScreensaver();
        checkSettingsShortcut();
        if (dirty) {
            const auto activities = Application::getActivitiesStack();
            if (!activities.empty() && activities.back()->getContentView() == frame)
                render();
        }
        if (!homeJob.valid() || !job.valid())
            posters.tick(session);
        updateBackdrop();
        updateDownload();
        tickSeekPreview();
        if (music)
            music->tick();
        if (video) {
            video->tick();
            finishSubtitleRequest();
            if (video->isFailed() && videoStream && videoStream->directPlay && !videoFallbackAttempted) {
                videoFallbackAttempted = true;
                diagnostics::log("video", "direct_play_fallback");
                restartVideo(videoOptions, video->position(), video->isPaused());
            } else if (video->isEnded()) {
                finishVideo();
                startAutoplay();
            }
            else if (!videoFinished && video->isPlaying()) {
                const auto now = std::chrono::steady_clock::now();
                if (!videoReported) {
                    if (videoStream && videoStream->directPlay) {
                        if (videoStream->audioIndex)
                            video->selectTrack(false, *videoStream->audioIndex);
                        if (videoStream->subtitleIndex)
                            video->selectTrack(true, *videoStream->subtitleIndex);
                    }
                    if (!externalSubtitle.empty() && !video->setExternalSubtitle(externalSubtitle))
                        diagnostics::log("video", "text_subtitle_apply_failed");
                    sendPlayback(jellyfin::PlaybackEvent::Start);
                    videoReported = true;
                } else if (now >= nextPlaybackReport &&
                           (!playbackJob.valid() || playbackJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready)) {
                    sendPlayback(jellyfin::PlaybackEvent::Progress);
                }
            }
        }
    }

    const std::optional<update::Release>& stagedUpdate() const { return installUpdate; }

    // Called by Aurore's pre-destruction exit event, while views and GPU
    // services still exist. wait() below runs after Aurore has deleted them.
    void prepareExit()
    {
        ++autoplayGeneration; autoplayDialog = nullptr;
        remote.reset();
        finishVideo();
        if (video) video->stop();
        video = nullptr;
        music = nullptr;
    }

    void wait()
    {
        finishVideo();
        if (subtitleJob.valid())
            subtitleJob.wait();
        if (playbackJob.valid())
            playbackJob.wait();
        if (downloadJob.valid()) {
            downloadProgress->cancelled = true;
            downloadJob.wait();
        }
        if (job.valid()) {
            if (detailsCancellation)
                *detailsCancellation = true;
            job.wait();
        }
        if (homeJob.valid())
            homeJob.wait();
        if (autoUpdateJob.valid())
            autoUpdateJob.wait();
        if (offlineSync.valid())
            offlineSync.wait();
        if (previewJob.valid())
            previewJob.wait();
        posters.wait();
    }

private:
    Box* body;
    AppletFrame* frame;
    View* preferred = nullptr;
    const bool networkReady;
    const bool canInstallUpdate;
    std::string deviceId = makeDeviceId();
    Screen screen = Screen::Login;
    std::optional<Screen> loggedScreen;
    Operation operation = Operation::Check;
    std::future<Reply> job;
    bool dirty = true;
    bool loadFailed = false;
    Preferences preferences = Preferences::load();
    std::optional<NVGcolor> backgroundTint;
    SettingsPage settingsPage = SettingsPage::Appearance;
    std::string settingsFocus;
    std::string settingsReturnFocus;
    bool settingsChordHeld = false;
    std::string detailsFocus;
    std::string server;
    std::string username;
    std::optional<std::string> password;
    const char* loginFocus = nullptr;
    bool loginError = false;
    std::string message;
    std::string saveWarning;
    jellyfin::Session session;
    jellyfin::Page libraryPage;
    std::future<jellyfin::HomeFeed> homeJob;
    std::optional<jellyfin::HomeFeed> dashboard;
    std::string homeToken;
    bool homeRefreshPending = false;
    std::string dashboardNotice;
    std::string homeFocus;
    Label* railCaption = nullptr;
    std::string selectedHomeTile;
    std::string featuredMovie;
    int appliedBackgroundStyle = -1;
    int appliedTitleBar = -1;
    Time saverSince = getCPUTimeUsec();
    Time saverInput = 0;
    Time saverFrame = 0;
    size_t saverIndex = 0;
    std::set<std::string> selectedDownloads;
    std::string githubToken;
    std::future<std::optional<update::Release>> autoUpdateJob;
    bool automaticUpdateStarted = false;
    std::optional<update::Release> availableUpdate;
    std::optional<update::Release> installUpdate;
    jellyfin::Page itemPage;
    jellyfin::Item selected;
    std::optional<jellyfin::MediaDetails> media;
    std::optional<jellyfin::Item> nextEpisode;
    bool playEpisodeOnReady = false;
    std::shared_ptr<std::atomic<bool>> detailsCancellation;
    std::optional<jellyfin::VideoSource> videoStream;
    jellyfin::VideoOptions videoOptions;
    bool videoStartPaused = false;
    bool videoReported = false;
    bool videoFinished = false;
    std::string offlineName;
    std::vector<jellyfin::MediaSegment> segments;
    Dialog* autoplayDialog = nullptr;
    unsigned autoplayGeneration = 0;
    std::chrono::steady_clock::time_point autoplayAt;
    bool autoplayHandled = false;
    bool continuingEpisodes = false;
    int episodesPlayed = 0;
    std::future<void> offlineSync;
    std::unique_ptr<jellyfin::LocalRemote> remote;
    std::chrono::steady_clock::time_point remoteStatusAt{};
    std::string remoteToken;
    bool remoteFailed = false;
    std::chrono::steady_clock::time_point remoteRetryAt{};
    std::vector<nlohmann::json> remotePending;
    std::vector<jellyfin::Item> musicQueue;
    std::optional<nlohmann::json> remoteOptions;
    double remoteMusicStart = 0;

    std::future<std::pair<std::string,std::string>> previewJob;
    std::string previewKey, previewEncoded, previewFrame;


    std::string externalSubtitle;
    std::future<std::string> subtitleJob;
    int requestedSubtitle = -1;
    bool videoFallbackAttempted = false;
    bool refreshAfterPlayback = false;
    std::shared_future<void> playbackJob;
    std::string lastStoppedVideo;
    std::chrono::steady_clock::time_point nextPlaybackReport;
    VideoPlayer* video = nullptr;
    size_t mediaVersion = 0;
    bool showMediaDetails = false;
    std::future<std::string> downloadJob;
    std::shared_ptr<jellyfin::DownloadProgress> downloadProgress;
    std::string downloadTitle;
    std::string downloadNotice;
    Label* downloadLabel = nullptr;
    std::vector<Folder> folders;
    std::string restoreItem;
    PosterGallery posters;
    MusicPlayer* music = nullptr;
    std::optional<jellyfin::Item> themeTrack;

    jellyfin::Session subtitleSession() const
    {
        if (!offlineName.empty()) {
            const auto state = ClientState::offline(offlineName);
            if (!state.empty()) return {state.value("server", ""), "", state.value("userId", ""), ""};
        }
        return session;
    }

    void prepareMusic()
    {
        musicQueue.clear();
        if (folders.empty() || folders.back().id.empty()) { screen = Screen::Music; dirty = true; return; }
        const auto parent = folders.back().id;
        const bool playlist = folders.back().owner.type == "Playlist";
        run(Operation::PrepareMusic, "music/preparing"_i18n, [connection = session, parent, playlist](Reply& reply) {
            // Fetch the whole album/playlist up to the bounded playback queue.
            for (int offset = 0; offset < 512; offset += 100) {
                auto page = playlist ? jellyfin::playlistTracks(connection, parent, offset, std::min(100, 512-offset))
                    : jellyfin::children(connection, parent, offset, std::min(100, 512-offset));
                for (auto& item : page.items) if (item.type == "Audio") reply.page.items.push_back(std::move(item));
                if (page.items.empty() || offset + int(page.items.size()) >= page.total) break;
            }
        });
    }

    void tickRemote()
    {
        if (!preferences.remoteControl || session.token.empty() || !networkReady) {
            remote.reset(); remoteToken.clear(); remotePending.clear(); remoteFailed = false; return;
        }
        const auto connectionKey = session.server + "\n" + session.userId + "\n" + session.token;
        if (remoteToken != connectionKey) {
            remote.reset(); remotePending.clear(); remoteToken = connectionKey;
            remoteRetryAt = {}; remoteFailed = false;
        }
        if (!remote) {
            const auto now = std::chrono::steady_clock::now();
            if (now < remoteRetryAt) return;
            remoteRetryAt = now + std::chrono::seconds(10);
            try {
                remote = std::make_unique<jellyfin::LocalRemote>(session, makeDeviceId());
                remoteStatusAt = {};
                remoteFailed = false;
            } catch (const std::exception&) {
                remoteFailed = true;
                diagnostics::log("remote", "local_server_failed");
            }
            if (screen == Screen::Settings) { preserveFocus(); dirty = true; }
            if (!remote) return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= remoteStatusAt) {
            publishRemoteStatus();
            remoteStatusAt = now + std::chrono::milliseconds(500);
        }
        // render() replaces the player after a completed Play job. Keep follow-up
        // pause/seek commands queued until that new player has been created.
        if (job.valid() || (screen == Screen::Video && (dirty || !video)) ||
            (screen == Screen::Music && (dirty || !music))) return;
        constexpr std::size_t maxEvents = 64;
        auto events = std::exchange(remotePending, {});
        for (auto& event : remote->poll(maxEvents - events.size())) {
            events.push_back(std::move(event));
        }
        for (const auto& event : events) {
            if (job.valid()) { remotePending.push_back(event); continue; }
            try {
                const auto type = event.value("MessageType", "");
                const auto data = event.value("Data", nlohmann::json::object());
                if (type == "Playstate") {
                    const auto command = data.value("Command", "");
                    if (command == "Stop" && (screen == Screen::Video || screen == Screen::Music)) back();
                    else if (command == "NextTrack") { if (music) music->nextTrack(); else if (video) advanceEpisode(); }
                    else if (command == "PreviousTrack") { if (music) music->previousTrack(); }
                    else if (command == "Pause" || command == "Unpause" || command == "PlayPause") {
                        if (video) video->setPaused(command == "Pause" || (command == "PlayPause" && !video->isPaused()));
                        if (music) music->setPaused(command == "Pause" || (command == "PlayPause" && !music->isPaused()));
                    } else if (command == "Seek" || command == "Rewind" || command == "FastForward") {
                        double target = command == "Seek" ? data.value("SeekPositionTicks", 0.0)/1e7 :
                            (video ? video->position() : music ? music->position() : 0) + (command == "Rewind" ? -10 : 10);
                        if (std::isfinite(target)) {
                            target = std::clamp(target, 0.0, 359999.0);
                            if (video) seekVideo(target);
                            if (music) music->seekTo(target);
                        }
                    }
                } else if (type == "GeneralCommand" && video) {
                    if (data.contains("ExpectedItemId") &&
                        (data["ExpectedItemId"] != selected.id || screen != Screen::Video || !video->isPlaying()))
                        continue;
                    const auto name = data.value("Name", "");
                    const auto args = data.value("Arguments", nlohmann::json::object());
                    const auto raw = args.value("Index", "");
                    std::size_t consumed = 0; const int index = std::stoi(raw, &consumed);
                    if (consumed != raw.size() || index < -1 || index > 4096) continue;
                    const bool subtitle = name == "SetSubtitleStreamIndex";
                    if (name != "SetAudioStreamIndex" && !subtitle) continue;
                    if (video->selectTrack(subtitle, index)) {
                        if (subtitle) {
                            requestedSubtitle = -1;
                            videoOptions.subtitleIndex = index;
                            videoOptions.separateSubtitle = false;
                            externalSubtitle.clear();
                        }
                        else videoOptions.audioIndex = index;
                    } else if (subtitle && index < 0 && video->clearExternalSubtitle()) {
                        requestedSubtitle = -1;
                        videoOptions.subtitleIndex = -1; videoOptions.separateSubtitle = false; externalSubtitle.clear();
                    } else if (subtitle && !subtitleJob.valid()) {
                        if (const auto* version = currentVideoVersion()) {
                            const auto track = std::ranges::find(version->subtitles,index,&jellyfin::MediaTrack::index);
                            if (track != version->subtitles.end() && jellyfin::isTextSubtitle(*track)) {
                                subtitleJob = std::async(std::launch::async,[connection=session,item=selected,version=*version,index] {
                                    return jellyfin::textSubtitle(connection,item,version,index);
                                });
                                requestedSubtitle = index;
                            }
                        }
                    } else if (!subtitle) {
                        auto options = videoOptions; options.audioIndex = index;
                        restartVideo(options,video->position(),video->isPaused());
                    }
                } else if (type == "Play" && data.contains("ItemIds") && data["ItemIds"].is_array()) {
                    auto ids = data["ItemIds"];
                    if (ids.empty() || ids.size() > 512) continue;
                    const int startIndex = data.value("StartIndex", 0);
                    if (startIndex < 0 || startIndex >= static_cast<int>(ids.size())) continue;

                    const auto mode = data.value("PlayCommand", "PlayNow");
                    if (mode != "PlayNow" && !music) continue;
                    finishVideo(); if (video) video->stop(); if (music && mode == "PlayNow") music->stop();
                    remoteOptions = data;
                    if (mode == "PlayNow") { cancelAutoplay(); themeTrack.reset(); screen = Screen::Details; dirty = true; }
                    detailsCancellation = std::make_shared<std::atomic<bool>>(false);
                    run(Operation::RemotePlay, "music/preparing"_i18n, [connection = session, ids, mode, startIndex, cancel = detailsCancellation](Reply& reply) {
                        int position = 0;
                        for (const auto& id : ids) {
                            const bool initial = position++ == startIndex;
                            if (!id.is_string()) continue;
                            auto item = jellyfin::itemById(connection, id.get<std::string>(), cancel.get());
                            item.queuePosition = position - 1;
                            if (initial) reply.item = item;
                            if (item.type == "Audio") reply.page.items.push_back(item);
                            if (isVideo(item) && initial) {
                                reply.details = jellyfin::mediaDetails(connection, item);
                                try { reply.segments = jellyfin::mediaSegments(connection, item); } catch (...) {}
                                try { reply.nextEpisode = jellyfin::nextEpisode(connection, item); } catch (...) {}
                                break;
                            }
                        }
                        if (mode != "PlayNow") reply.textSubtitle = mode;
                    });
                }
            } catch (const std::exception&) { diagnostics::log("remote", "invalid_command"); }
        }
    }

    void publishRemoteStatus()
    {
        nlohmann::json status{{"title", video ? selected.name : music ? music->currentTrack().name : ""},
            {"active", video != nullptr || music != nullptr},
            {"paused", video ? video->isPaused() : music ? music->isPaused() : false},
            {"position", video ? video->position() : music ? music->position() : 0.0},
            {"duration", video ? videoDuration() : music ? music->currentTrack().runtimeSeconds : 0.0}};
        if (video && videoStream && screen == Screen::Video && video->isPlaying()) {
            auto& tracks = status["tracks"];
            tracks["itemId"] = selected.id;
            for (bool subtitles : {false, true}) {
                auto current = subtitles ? videoOptions.subtitleIndex : videoOptions.audioIndex;
                if (!subtitles && !current)
                    current = videoStream->audioIndex;
                if (videoStream->directPlay && !(subtitles && videoOptions.separateSubtitle)) {
                    const auto active = video->activeTrack(subtitles);
                    if (active >= 0 || subtitles)
                        current = active;
                }
                auto options = nlohmann::json::array();
                if (!offlineName.empty()) {
                    for (const auto& [index, label] : video->tracks(subtitles))
                        options.push_back({{"index", index}, {"label", label}});
                } else if (const auto* version = currentVideoVersion()) {
                    for (const auto& track : subtitles ? version->subtitles : version->audio) {
                        if (track.index >= 0 && track.index <= 4096 &&
                            (!subtitles || videoStream->directPlay || jellyfin::isTextSubtitle(track)))
                            options.push_back({{"index", track.index}, {"label", mediaTrackLabel(track)}});
                    }
                }
                if (subtitles && (!options.empty() || current.value_or(-1) >= 0))
                    options.insert(options.begin(), nlohmann::json{{"index", -1}, {"label", "Off"}});
                auto& menu = tracks[subtitles ? "subtitles" : "audio"];
                menu["options"] = std::move(options);
                menu["selected"] = current ? nlohmann::json(*current) : nlohmann::json(nullptr);
                menu["busy"] = subtitles && requestedSubtitle >= 0 && subtitleJob.valid();
            }
        }
        remote->setStatus(std::move(status));
    }

    void tickSeekPreview()
    {
        if (previewJob.valid() && previewJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try { auto result = previewJob.get(); previewKey = std::move(result.first); previewEncoded = std::move(result.second); }
            catch (const std::exception&) { previewEncoded.clear(); }
        }
        if (!video) { previewKey.clear(); previewEncoded.clear(); previewFrame.clear(); return; }
        const auto target = video->previewPosition();
        if (!target || !media || !offlineName.empty()) {
            if (previewEncoded.empty()) {
                previewKey.clear();
                previewFrame.clear();
            }
            video->previewImage()->setVisibility(Visibility::GONE); return;
        }
        std::string key, frameKey;
        int x = 0, y = 0, width = 0, height = 0;
        std::optional<jellyfin::Trickplay> sprite;
        std::optional<jellyfin::Chapter> chapter;
        int page = 0;
        if (!media->trickplay.empty()) {
            const auto* version = currentVideoVersion();
            const auto it = version ? std::ranges::find(media->trickplay, version->id, &jellyfin::Trickplay::mediaSourceId) : media->trickplay.end();
            sprite = it == media->trickplay.end() ? media->trickplay.front() : *it;
            const int frame = static_cast<int>(std::clamp(*target * 1000 / sprite->intervalMs, 0.0, double(sprite->thumbnailCount-1)));
            const int cells = sprite->tileWidth * sprite->tileHeight;
            page = frame/cells; const int cell = frame%cells;
            x = (cell%sprite->tileWidth)*sprite->width; y = (cell/sprite->tileWidth)*sprite->height;
            width = sprite->width; height = sprite->height;
            key = session.server + "|" + session.userId + "|" + selected.id + sprite->mediaSourceId + ":" + std::to_string(sprite->width) + ":" + std::to_string(page);
            frameKey = key + ":" + std::to_string(cell);
        } else {
            for (const auto& entry : media->chapters)
                if (entry.startSeconds <= *target && !entry.imageTag.empty()) chapter = entry;
            if (!chapter) { video->previewImage()->setVisibility(Visibility::GONE); return; }
            key = session.server + "|" + session.userId + "|" + selected.id + ":chapter:" + std::to_string(chapter->index);
            frameKey = key;
        }
        if (key != previewKey) {
            video->previewImage()->setVisibility(Visibility::GONE);
            if (!previewJob.valid()) {
                try {
                    previewJob = std::async(std::launch::async,
                        [connection = session, item = selected, sprite, chapter, page, key] {
                            std::string image;
                            try {
                                image = sprite ? jellyfin::trickplayImage(connection, item, *sprite, page) :
                                    jellyfin::chapterImage(connection, item, *chapter);
                            } catch (const std::exception&) {}
                            return std::pair{key, std::move(image)};
                        });
                } catch (const std::exception&) {
                    diagnostics::log("video", "preview_worker_start_failed");
                    previewKey = std::move(key);
                    previewEncoded.clear();
                }
            }
            return;
        }
        if (frameKey == previewFrame) {
            video->previewImage()->setVisibility(previewEncoded.empty() ? Visibility::GONE : Visibility::VISIBLE); return;
        }
        previewFrame = frameKey;
        bool loaded = false;
        if (sprite && !previewEncoded.empty() && previewEncoded.size() <= 4*1024*1024) {
            const auto* bytes = reinterpret_cast<const unsigned char*>(previewEncoded.data());
            int sw,sh,channels;
            if (stbi_info_from_memory(bytes,previewEncoded.size(),&sw,&sh,&channels) && sw>0 && sh>0 &&
                sw<=4096 && sh<=4096 && static_cast<long long>(sw)*sh<=4*1024*1024 && x+width<=sw && y+height<=sh) {
                auto* rgba = stbi_load_from_memory(bytes,previewEncoded.size(),&sw,&sh,&channels,4);
                if (rgba) {
                    std::vector<unsigned char> crop(width*height*4);
                    for (int row=0;row<height;++row) std::copy_n(rgba+((y+row)*sw+x)*4,width*4,crop.data()+row*width*4);
                    stbi_image_free(rgba);
                    video->previewImage()->setImageFromRGBA(crop.data(),width,height); loaded = true;
                }
            }
        } else if (!sprite) loaded = PosterGallery::loadImage(video->previewImage(),previewEncoded);
        if (!loaded) previewEncoded.clear();
        video->previewImage()->setVisibility(loaded ? Visibility::VISIBLE : Visibility::GONE);
    }

    void accountButtons(Box* card)
    {
        std::vector<jellyfin::SavedLogin> accounts;
        try { accounts = ClientState::accounts(); } catch (const std::exception&) {}
        for (const auto& account : accounts) {
            if (account.session.server == session.server && account.session.userId == session.userId) continue;
            button(card, "account-" + account.session.userId, account.username + " - " + account.session.server,
                [this, account] {
                    finishVideo();
                    if (video) video->stop();
                    if (music) music->stop();
                    clearSession({});
                    session = account.session; server = session.server; deviceId = session.deviceId;
                    username = account.username;
                    try { jellyfin::saveLogin(session, username); } catch (const std::exception&) {}
                    screen = Screen::Home; dirty = true; loadLibraries();
                });
        }
        if (!session.token.empty()) button(card, "add-account", "app/add_account"_i18n, [this] {
            try { ClientState::remember({session, username}); } catch (const std::exception&) {}
            clearSession({}); server.clear(); dirty = true;
        });
    }

    void playOffline(const std::string& name)
    {
        try {
            const auto path = jellyfin::downloadedPath(name);
            auto state = nlohmann::json::object();
            try {
            state = ClientState::offline(name);
            if (state.empty()) {
                jellyfin::Item item; item.id = name; item.name = name;
                ClientState::registerDownload({ClientState::OfflineServer, "offline", "local", ""}, item, name);
                state = ClientState::offline(name);
            }
            } catch (const std::exception&) { diagnostics::log("offline", "metadata_unavailable"); }
            selected = {}; selected.id = state.value("itemId", name);
            selected.name = state.value("title", name); selected.type = "Video";
            selected.runtimeSeconds = state.value("duration", 0.0);
            media.reset(); nextEpisode.reset(); segments.clear();
            offlineName = name; autoplayHandled = true;
            externalSubtitle.clear(); videoOptions = {};
            videoOptions.startSeconds = state.value("played", false) ? 0.0 : state.value("position", 0.0);
            jellyfin::VideoSource source; source.url = path; source.directPlay = true;
            videoStream = std::move(source); videoStartPaused = false;
            videoReported = false; videoFinished = false;
            screen = Screen::Video; dirty = true;
        } catch (const std::exception& e) { subtitleRequestFailed(e.what()); }
    }

    void tickOfflineSync()
    {
        if (offlineSync.valid()) {
            if (offlineSync.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            try { offlineSync.get(); } catch (const std::exception&) {}
        }
        if (session.token.empty() || !networkReady || screen == Screen::Video || screen == Screen::Music) return;
        static auto retry = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() < retry) return;
        retry = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        std::vector<nlohmann::json> entries;
        try { entries = ClientState::pending(session); } catch (const std::exception&) { return; }
        if (entries.empty()) return;
        try {
            offlineSync = std::async(std::launch::async, [connection = session, entries = std::move(entries)] {
                for (const auto& entry : entries) {
                    try {
                        jellyfin::Item item; item.id = entry.value("itemId", "");
                        const double position = entry.value("position", 0.0);
                        jellyfin::syncOfflineProgress(connection, item, position, entry.value("played", false));
                        ClientState::markSynced(entry);
                    } catch (const std::exception&) {}
                }
            });
        } catch (const std::exception&) {
            diagnostics::log("offline", "sync_worker_start_failed");
        }
    }

    void cancelAutoplay()
    {
        ++autoplayGeneration;
        if (auto* dialog = std::exchange(autoplayDialog, nullptr)) dialog->close();
    }

    void startAutoplay()
    {
        if (autoplayHandled) return;
        autoplayHandled = true;
        ++episodesPlayed;
        if (!preferences.autoplay || !nextEpisode || !offlineName.empty() ||
            (preferences.episodeLimit > 0 && episodesPlayed >= preferences.episodeLimit)) return;
        ++autoplayGeneration;
        autoplayAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        autoplayDialog = new Dialog(getStr("video/autoplay_countdown", 10));
        autoplayDialog->setCancelable(false);
        autoplayDialog->setDismissOnButtonClick(false);
        autoplayDialog->addButton("app/cancel"_i18n, [this] { cancelAutoplay(); });
        autoplayDialog->addButton("video/next_episode"_i18n, [this] {
            auto* dialog = std::exchange(autoplayDialog, nullptr);
            const auto generation = ++autoplayGeneration;
            if (dialog) dialog->close([this, generation] {
                if (generation == autoplayGeneration && screen == Screen::Video) advanceEpisode();
            });
        });
        auto* dialog = autoplayDialog;
        autoplayDialog->setCloseCallback([this, dialog] { if (autoplayDialog == dialog) { ++autoplayGeneration; autoplayDialog = nullptr; } });
        autoplayDialog->open();
    }

    void tickAutoplay()
    {
        if (!autoplayDialog) return;
        const auto now = std::chrono::steady_clock::now();
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(autoplayAt - now).count();
        if (now >= autoplayAt) {
            auto* dialog = std::exchange(autoplayDialog, nullptr);
            const auto generation = autoplayGeneration;
            dialog->close([this, generation] { if (generation == autoplayGeneration && screen == Screen::Video) advanceEpisode(); });
        } else autoplayDialog->setText(getStr("video/autoplay_countdown", seconds + 1));
    }

    void applyLanguage()
    {
        auto language = preferences.language;
        if (language == "auto") {
            const auto system = localeFromSystem(Application::getLocale());
            language = system == "es" || system == "es-419" ? "es-419" : "en-US";
        }
        loadTranslations(language);
    }

    void applyTheme()
    {
        Theme::reset();
        if (preferences.theme == 0)
            (void)Theme::load("name = Black\ninherit = dark\nbackground = #141414\nsurface = #202020\n");
        if (preferences.theme == 2)
            (void)Theme::load("name = AMOLED\ninherit = dark\nbackground = #000000\nsurface = #101010\n");
        if (preferences.theme == 3)
            (void)Theme::load("name = Cinema Red\ninherit = dark\nbackground = #101010\nsurface = #1c1c1c\naccent = #ff5263\n");
        if (preferences.theme == 4)
            (void)Theme::load("name = Midnight Blue\ninherit = dark\nbackground = #090f26\nsurface = #17213d\naccent = #76c8ff\n");
        if (preferences.theme == 5)
            (void)Theme::load("name = Velvet Plum\ninherit = dark\nbackground = #180c1c\nsurface = #2b172f\naccent = #f689bc\n");
        appliedBackgroundStyle = -1;
        Application::getPlatform()->setThemeVariant(preferences.theme == 1 ? ThemeVariant::LIGHT : ThemeVariant::DARK);
    }

    void preserveFocus()
    {
        const auto activities = Application::getActivitiesStack();
        if (activities.empty() || activities.back()->getContentView() != frame)
            return;
        if (auto* focus = Application::getCurrentFocus()) {
            if (screen == Screen::Home)
                homeFocus = focus->getId();
            else if (screen == Screen::Browse)
                restoreItem = focus->getId().starts_with("item-") ? focus->getId().substr(5) : "";
            else if (screen == Screen::Details)
                detailsFocus = focus->getId();
            else if (screen == Screen::Settings)
                settingsFocus = focus->getId();
        }
    }

    std::string sidebarAction() const
    {
        return preferences.sidebarCollapsed ? "app/expand_sidebar"_i18n : "app/collapse_sidebar"_i18n;
    }

    void toggleSidebar()
    {
        if (screen != Screen::Home || job.valid())
            return;
        preserveFocus();
        preferences.sidebarCollapsed = !preferences.sidebarCollapsed;
        savePreferences();
        dirty = true;
    }

    void openSettings()
    {
        const auto* focus = Application::getCurrentFocus();
        settingsReturnFocus = focus ? focus->getId() : "";
        message.clear();
        screen = Screen::Settings;
        dirty = true;
    }

    void checkSettingsShortcut()
    {
        const auto& buttons = Application::getControllerState().buttons;
        const bool both = buttons[BUTTON_LSB] && buttons[BUTTON_RSB];
        const bool wasHeld = std::exchange(settingsChordHeld, both);
        if (!both || wasHeld || screen != Screen::Home || job.valid())
            return;
        const auto activities = Application::getActivitiesStack();
        if (!activities.empty() && activities.back()->getContentView() == frame)
            openSettings();
    }

    void updateBackdrop()
    {
        auto tint = preferences.posterColors && (screen == Screen::Home || screen == Screen::Browse)
            ? posters.focusColor(Application::getCurrentFocus()) : std::nullopt;
        if (!tint) {
            const int style = (screen == Screen::Saver || screen == Screen::Video) ? 0 : preferences.backgroundStyle;
            const bool animate = style == 2 && !Application::getReduceMotion();
            if (backgroundTint || appliedBackgroundStyle != style || animate) {
                if (style == 0) {
                    body->setBackground(ViewBackground::NONE);
                } else {
                    const auto base = Application::getTheme().getColor("aurore/background");
                    const auto accent = Application::getTheme().getColor("cadran/teal");
                    const float strength = animate
                        ? 0.13f + 0.09f * std::sin(static_cast<double>(getCPUTimeUsec()) / 3'000'000.0) : 0.15f;
                    body->setBackgroundLinearGradient(base, nvgRGBf(std::lerp(base.r, accent.r, strength),
                        std::lerp(base.g, accent.g, strength), std::lerp(base.b, accent.b, strength)),
                        ViewBackground::VERTICAL_LINEAR);
                }
                Application::requestRedraw();
            }
            appliedBackgroundStyle = style;
        } else if (!backgroundTint || tint->r != backgroundTint->r || tint->g != backgroundTint->g ||
                   tint->b != backgroundTint->b) {
            auto base = Application::getTheme().getColor("aurore/background");
            constexpr float strength = 0.09f;
            body->setBackgroundLinearGradient(base, nvgRGBf(std::lerp(base.r, tint->r, strength),
                std::lerp(base.g, tint->g, strength), std::lerp(base.b, tint->b, strength)),
                ViewBackground::HORIZONTAL_LINEAR);
            Application::requestRedraw();
        }
        backgroundTint = tint;
    }

    void startDownload(jellyfin::DownloadQuality quality = jellyfin::DownloadQuality::Original)
    {
        if (downloadJob.valid())
            return;
        auto progress = std::make_shared<jellyfin::DownloadProgress>();
        downloadTitle = selected.name;
        downloadNotice.clear();
        try {
            downloadJob = std::async(std::launch::async, [connection = session, item = selected, progress, quality] {
                auto path = jellyfin::download(connection, item, *progress, quality);
                try { ClientState::registerDownload(connection, item, path); }
                catch (const std::exception&) { diagnostics::log("offline", "metadata_save_failed"); }
                return path;
            });
            downloadProgress = std::move(progress);
        } catch (const std::exception&) {
            downloadNotice = "app/download_start_failed"_i18n;
        }
        dirty = true;
    }

    void updateDownload()
    {
        if (!downloadJob.valid())
            return;
        if (downloadJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                const auto path = downloadJob.get();
                if (!session.token.empty())
                    downloadNotice = getStr("app/saved_download", path.substr(path.find_last_of('/') + 1));
            } catch (const jellyfin::Error& error) {
                if (!session.token.empty())
                    downloadNotice = localizeError(error.what());
            } catch (const std::exception&) {
                if (!session.token.empty())
                    downloadNotice = "app/download_failed"_i18n;
            }
            downloadProgress.reset();
            if (screen != Screen::Music && screen != Screen::Video) {
                preserveFocus();
                dirty = true;
            }
        } else if (downloadLabel) {
            const auto received = downloadProgress->received.load();
            const auto total = downloadProgress->total.load();
            auto status = downloadProgress->cancelled ? "app/download_cancelling"_i18n :
                getStr("app/download_progress", downloadTitle, fileSize(received));
            if (total && !downloadProgress->cancelled)
                status += " / " + fileSize(total);
            if (downloadLabel->getFullText() != status)
                downloadLabel->setText(status);
        }
    }

    template <class Work>
    void run(Operation kind, std::string pending, Work work)
    {
        if ((!networkReady && kind != Operation::RemoveDownloads) || job.valid())
            return;
        const char* name = operationNames[static_cast<size_t>(kind)];
        diagnostics::log(name, "begin");
        try {
            job = std::async(std::launch::async, [kind, name, work = std::move(work)] {
                Reply reply;
                try {
                    work(reply);
                } catch (const jellyfin::Error& error) {
                    reply.error = localizeError(error.what());
                    reply.status = error.status;
                } catch (const std::exception& error) {
                    reply.error = kind == Operation::CheckUpdate || kind == Operation::StageUpdate
                        ? localizeError(error.what()) : "app/response_failed"_i18n;
                }
                if (reply.error.empty())
                    diagnostics::log(name, "complete");
                else
                    diagnostics::log(name, "failed", reply.status);
                return reply;
            });
            operation = kind;
            message = std::move(pending);
            loginError = false;
            loadFailed = false;
        } catch (const std::exception&) {
            diagnostics::log(name, "worker_start_failed");
            message = "app/request_failed"_i18n;
            loginError = screen == Screen::Login;
            loadFailed = kind == Operation::Browse || kind == Operation::Libraries;
        }
        if (kind != Operation::RemotePlay || !music) dirty = true;
    }

    void complete(Reply reply)
    {
        bool playEpisode = false;
        if (operation == Operation::Details) {
            playEpisode = std::exchange(playEpisodeOnReady, false);
            detailsCancellation.reset();
            if (screen != Screen::Details) {
                preserveFocus();
                dirty = true;
                return;
            }
            preserveFocus();
        }
        if (screen == Screen::Settings && operation == Operation::Check)
            preserveFocus();
        if (operation == Operation::RemotePlay && music && remoteOptions &&
            remoteOptions->value("PlayCommand", "PlayNow") != "PlayNow") {
            if (!reply.error.empty()) subtitleRequestFailed(reply.error);
            else if (!music->appendTracks(std::move(reply.page.items), reply.textSubtitle == "PlayNext"))
                subtitleRequestFailed("app/response_failed"_i18n);
            remoteOptions.reset(); return;
        }
        dirty = true;
        message.clear();
        if (operation == Operation::SignOut) {
            clearSession(reply.error.empty() || reply.status == 401 ? "app/signed_out"_i18n
                : "app/signout_unconfirmed"_i18n);
            return;
        }
        if (!reply.error.empty()) {
            if (operation == Operation::RemotePlay) remoteOptions.reset();
            if (reply.status == 401 && (operation == Operation::Libraries || operation == Operation::Browse ||
                                        operation == Operation::Details || operation == Operation::ItemAction ||
                                        operation == Operation::ThemeSong)) {
                try {
                    jellyfin::forgetLogin();
                    clearSession("app/session_expired"_i18n);
                } catch (const jellyfin::Error&) {
                    clearSession("app/expired_local"_i18n);
                }
                return;
            }
            loadFailed = operation == Operation::Browse || operation == Operation::Libraries;
            const bool denied = operation == Operation::SignIn && (reply.status == 401 || reply.status == 403);
            message = denied
                ? "app/sign_in_denied"_i18n
                : std::move(reply.error);
            if (screen == Screen::Login) {
                loginError = true;
                loginFocus = denied ? "password" : "server";
            }
            return;
        }

        switch (operation) {
            case Operation::PrepareVideo:
                externalSubtitle = std::move(reply.textSubtitle);
                videoOptions.separateSubtitle = !externalSubtitle.empty();
                videoStream = std::move(reply.videoSource);
                if (videoStream) {
                    if (video)
                        video->stop();
                    video = nullptr;
                    videoOptions.subtitleIndex = videoStream->subtitleIndex;
                    screen = Screen::Video;
                }
                break;
            case Operation::PrepareMusic:
                musicQueue = std::move(reply.page.items); screen = Screen::Music; break;
            case Operation::RemotePlay:
                if (!reply.textSubtitle.empty() && music) {
                    if (!music->appendTracks(std::move(reply.page.items), reply.textSubtitle == "PlayNext"))
                        subtitleRequestFailed("app/response_failed"_i18n);
                    remoteOptions.reset(); break;
                }
                if (reply.item) {
                    selected = *reply.item; mediaVersion = 0; media = std::move(reply.details);
                    nextEpisode = std::move(reply.nextEpisode); segments = std::move(reply.segments);
                    if (selected.type == "Audio") {
                        musicQueue = std::move(reply.page.items);
                        remoteMusicStart = 0;
                        if (remoteOptions && remoteOptions->contains("StartPositionTicks") && (*remoteOptions)["StartPositionTicks"].is_number()) {
                            const double seconds = (*remoteOptions)["StartPositionTicks"].get<double>() / 1e7;
                            if (std::isfinite(seconds)) remoteMusicStart = std::clamp(seconds, 0.0, 359999.0);
                        }
                        remoteOptions.reset(); themeTrack.reset(); screen = Screen::Music;
                    }
                    else { playVideo(); }
                }
                break;
            case Operation::Check:
                message = "app/connection_ok"_i18n;
                break;
            case Operation::SignIn:
                session = std::move(reply.session);
                try {
                    jellyfin::saveLogin(session, username);
                    ClientState::remember({session, username});
                } catch (const jellyfin::Error&) {
                    saveWarning = "app/login_save_failed"_i18n;
                }
                screen = Screen::Home;
                loadLibraries();
                break;
            case Operation::Libraries:
                libraryPage = std::move(reply.page);
                loadDashboard();
                break;
            case Operation::Browse:
                itemPage = std::move(reply.page);
                if (reply.series) {
                    folders.back().owner.played = reply.series->played;
                    folders.back().owner.favorite = reply.series->favorite;
                    folders.back().owner.backdropTag = reply.series->backdropTag;
                    folders.back().owner.unwatched = reply.series->unwatched;
                    folders.back().series = std::move(reply.series);
                }
                if (const int start = folders.back().start;
                    start > 0 && itemPage.items.empty() && start >= itemPage.total) {
                    const int limit = pageLimit();
                    folders.back().start = (std::max(1, itemPage.total) - 1) / limit * limit;
                    restoreItem.clear();
                    loadItems();
                }
                break;
            case Operation::Details:
                selected.played = reply.details.played;
                selected.favorite = reply.details.favorite;
                if (reply.details.playbackPositionSeconds)
                    selected.playbackPositionSeconds = *reply.details.playbackPositionSeconds;
                segments = std::move(reply.segments);
                media = std::move(reply.details);
                nextEpisode = std::move(reply.nextEpisode);
                if (playEpisode)
                    playVideo();
                break;
            case Operation::ItemAction:
                if (reply.item) {
                    if (screen == Screen::Details)
                        selected = *reply.item;
                    else if (!folders.empty())
                        folders.back().owner = *reply.item;
                    if (auto current = std::ranges::find(itemPage.items, reply.item->id, &jellyfin::Item::id);
                        current != itemPage.items.end())
                        *current = *reply.item;
                    loadDashboard();
                    if (screen == Screen::Browse && folders.back().owner.type == "Series")
                        loadItems();
                }
                break;
            case Operation::ThemeSong:
                if (reply.item) {
                    themeTrack = std::move(reply.item);
                    screen = Screen::Music;
                } else {
                    message = "app/no_theme_song"_i18n;
                }
                break;
            case Operation::RemoveDownloads:
                selectedDownloads.clear();
                message = "app/downloads_deleted"_i18n;
                break;
            case Operation::CheckUpdate:
                availableUpdate = std::move(reply.release);
                message = availableUpdate ? getStr("app/update_available", availableUpdate->version) : "app/update_current"_i18n;
                break;
            case Operation::StageUpdate:
                installUpdate = std::move(reply.release);
                Application::quit();
                break;
            case Operation::SignOut:
                break;
        }
    }

    void clearSession(const std::string& notice)
    {
        remote.reset(); remoteToken.clear(); remotePending.clear(); musicQueue.clear(); remoteOptions.reset();
        previewKey.clear(); previewEncoded.clear(); previewFrame.clear();
        episodesPlayed = 0; continuingEpisodes = false;

        if (downloadJob.valid())
            downloadProgress->cancelled = true;
        session = {};
        settingsPage = SettingsPage::Appearance;
        settingsFocus.clear();
        settingsReturnFocus.clear();
        selectedDownloads.clear();
        githubToken.clear();
        availableUpdate.reset();
        downloadNotice.clear();
        username.clear();
        password.reset();
        saveWarning.clear();
        loginFocus = nullptr;
        loginError = false;
        folders.clear();
        libraryPage = {};
        dashboard.reset();
        homeRefreshPending = false;
        dashboardNotice.clear();
        homeFocus.clear();
        selectedHomeTile.clear();
        lastStoppedVideo.clear();
        featuredMovie.clear();
        itemPage = {};
        selected = {};
        media.reset();
        nextEpisode.reset();
        playEpisodeOnReady = false;
        videoStream.reset();
        restoreItem.clear();
        posters.forgetSession();
        loadFailed = false;
        screen = Screen::Login;
        message = notice;
        dirty = true;
    }

    void checkConnection()
    {
        if (server.empty()) {
            showLoginError("app/server_needed"_i18n, "server");
            return;
        }
        run(Operation::Check, "app/checking_connection"_i18n, [address = server](Reply&) {
            jellyfin::checkServer(address);
        });
    }

    void showLoginError(const std::string& text, const char* field)
    {
        message = text;
        loginFocus = field;
        loginError = dirty = true;
    }

    void editPassword(bool submit)
    {
        auto* ime = Application::getPlatform()->getImeManager();
        ime->openForPassword([this, submit](std::string value) {
            password = std::move(value);
            message.clear();
            loginError = false;
            dirty = true;
            if (submit)
                signIn();
        }, "app/password_prompt"_i18n, "app/password_hint"_i18n, 256);
    }

    void signIn()
    {
        if (server.empty()) {
            showLoginError("app/server_missing"_i18n, "server");
        } else if (!server.starts_with("https://")) {
            showLoginError("app/https_required"_i18n, "server");
        } else if (username.empty()) {
            showLoginError("app/username_missing"_i18n, "username");
        } else if (!password) {
            editPassword(true);
        } else {
            auto credential = std::exchange(password, std::nullopt);
            run(Operation::SignIn, "app/signing_in"_i18n,
                [address = server, device = deviceId, user = username, secret = std::move(*credential)](Reply& reply) {
                    reply.session = jellyfin::signIn(address, device, user, secret);
                });
        }
    }

    void loadLibraries()
    {
        run(Operation::Libraries, "app/loading_libraries"_i18n, [connection = session](Reply& reply) {
            reply.page = jellyfin::libraries(connection);
        });
    }

    void loadDashboard()
    {
        if (homeJob.valid()) {
            homeRefreshPending = true;
            return;
        }
        homeRefreshPending = false;
        diagnostics::log("dashboard", "begin");
        dashboardNotice.clear();
        try {
            homeToken = session.token;
            homeJob = std::async(std::launch::async, [connection = session, size = preferences.shelfSize] {
                return jellyfin::homeFeed(connection, size);
            });
        } catch (const std::exception&) {
            diagnostics::log("dashboard", "worker_start_failed");
            dashboardNotice = "app/shelves_failed"_i18n;
        }
    }

    void signOut()
    {
        try {
            ClientState::forgetAccount(session);
            jellyfin::forgetLogin();
        } catch (const jellyfin::Error& error) {
            message = localizeError(error.what());
            dirty = true;
            return;
        }
        run(Operation::SignOut, "app/signing_out"_i18n, [connection = session](Reply&) {
            jellyfin::signOut(connection);
        });
        if (!job.valid())
            clearSession("app/signout_unconfirmed"_i18n);
    }

    int pageLimit() const
    {
        const auto& folder = folders.back();
        return folder.owner.type == "Series" && folder.query.empty() ? 5 : preferences.pageSize;
    }

    void loadItems()
    {
        itemPage = {};
        run(Operation::Browse, folders.back().query.empty() ? "app/loading_titles"_i18n : "app/searching"_i18n,
            [connection = session, folder = folders.back(), limit = pageLimit()](Reply& reply) {
                reply.page = folder.owner.type == "Playlist" && folder.query.empty() && folder.sort == jellyfin::Sort::Default
                    ? jellyfin::playlistTracks(connection, folder.id, folder.start, limit)
                    : folder.id.empty() ? jellyfin::searchAll(connection, folder.start, limit, folder.query, folder.sort)
                    : jellyfin::children(connection, folder.id, folder.start, limit, folder.query, folder.sort);
                if (folder.owner.type == "Series" && !folder.series) {
                    try {
                        reply.series = jellyfin::mediaDetails(connection, folder.owner);
                    } catch (const jellyfin::Error& error) {
                        if (error.status == 401)
                            throw;
                    }
                }
            });
    }

    bool canTurnPage(int direction) const
    {
        if (screen != Screen::Browse || job.valid() || folders.empty())
            return false;
        const int start = folders.back().start;
        return direction < 0 ? start > 0 : start + pageLimit() < itemPage.total;
    }

    void turnPage(int direction)
    {
        if (!canTurnPage(direction))
            return;
        folders.back().start = std::max(0, folders.back().start + direction * pageLimit());
        restoreItem.clear();
        loadItems();
    }

    void search(std::string query)
    {
        const auto begin = query.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos)
            query.clear();
        else
            query = query.substr(begin, query.find_last_not_of(" \t\r\n") - begin + 1);

        auto& folder = folders.back();
        if (query.empty() && folder.id.empty()) {
            back();
            return;
        }
        if (query == folder.query)
            return;
        if (folder.query.empty())
            folder.unfilteredStart = folder.start;
        folder.start = query.empty() ? folder.unfilteredStart : 0;
        folder.query = std::move(query);
        restoreItem.clear();
        loadItems();
    }

    void searchDashboard()
    {
        Application::getPlatform()->getImeManager()->openForText([this](std::string query) {
            if (query.find_first_not_of(" \t\r\n") == std::string::npos)
                return;
            folders.push_back({.title = "app/search"_i18n});
            selectedHomeTile = "dashboard-search";
            screen = Screen::Browse;
            search(std::move(query));
        }, "app/search"_i18n, "app/dashboard_search_hint"_i18n, 96);
    }

    void sortLibrary()
    {
        const auto sort = static_cast<int>(folders.back().sort);
        std::vector<std::string> options{"app/default"_i18n, "app/sort_name"_i18n, "app/sort_newest"_i18n,
                                         "app/sort_year"_i18n, "app/sort_rating"_i18n};
        Application::pushActivity(new Activity(new Dropdown("app/sort_by"_i18n, options, [this](int index) {
            auto& folder = folders.back();
            folder.sort = static_cast<jellyfin::Sort>(index);
            folder.start = folder.unfilteredStart = 0;
            restoreItem.clear();
            loadItems();
        }, sort)));
    }

    void openFolder(const jellyfin::Item& item)
    {
        restoreItem.clear();
        folders.push_back({.id = item.id, .title = item.name, .owner = item});
        screen = Screen::Browse;
        loadItems();
    }

    void openTitle(const jellyfin::Item& item)
    {
        if (item.folder) {
            openFolder(item);
        } else {
            selected = item;
            detailsFocus.clear();
            media.reset();
            nextEpisode.reset();
            playEpisodeOnReady = false;
            mediaVersion = 0;
            showMediaDetails = false;
            screen = Screen::Details;
            dirty = true;
            if (isVideo(item))
                loadDetails();
        }
    }

    void loadDetails()
    {
        if (job.valid())
            return;
        detailsCancellation = std::make_shared<std::atomic<bool>>(false);
        run(Operation::Details, "app/loading_details"_i18n,
            [connection = session, item = selected, cancel = detailsCancellation,
             stop = selected.id == lastStoppedVideo ? playbackJob : std::shared_future<void>{}](Reply& reply) {
                if (stop.valid())
                    stop.wait();
                reply.details = jellyfin::mediaDetails(connection, item, cancel.get());
                try { reply.segments = jellyfin::mediaSegments(connection, item, cancel.get()); }
                catch (const std::exception&) {}
                if (item.type == "Episode" && !cancel->load()) {
                    try {
                        reply.nextEpisode = jellyfin::nextEpisode(connection, item, cancel.get());
                    } catch (const jellyfin::Error&) {
                        // Playback can still start when the episode list is unavailable.
                    }
                }
            });
    }

    void advanceEpisode()
    {
        if (job.valid() || !nextEpisode)
            return;
        cancelAutoplay();
        diagnostics::log("video", "next_episode");
        requestedSubtitle = -1;
        finishVideo();
        continuingEpisodes = true;
        auto episode = std::move(*nextEpisode);
        videoStream.reset();
        openTitle(episode);
        playEpisodeOnReady = job.valid();
    }

    const jellyfin::MediaVersion* currentVideoVersion() const
    {
        return media && mediaVersion < media->versions.size() ? &media->versions[mediaVersion] : nullptr;
    }

    double videoDuration() const
    {
        return media && media->runtimeSeconds > 0 ? media->runtimeSeconds : selected.runtimeSeconds;
    }

    void playVideo()
    {
        if (job.valid())
            return;
        offlineName.clear();
        if (!std::exchange(continuingEpisodes, false)) episodesPlayed = 0;
        autoplayHandled = false;
        requestedSubtitle = -1;
        externalSubtitle.clear();
        videoOptions = {};
        videoOptions.clientSubtitlesOnly = true;
        videoOptions.videoBitrate = preferences.videoBitrate;
        videoOptions.startSeconds = selected.playbackPositionSeconds;
        if (const double duration = videoDuration(); duration > 0)
            videoOptions.startSeconds = std::min(videoOptions.startSeconds, std::max(0.0, duration - 1));
        if (remoteOptions) {
            const auto request = std::exchange(remoteOptions, {});
            if (!request->value("ResumeFromBookmark", false)) {
                videoOptions.startSeconds = 0;
                if (request->contains("StartPositionTicks") && (*request)["StartPositionTicks"].is_number())
                    videoOptions.startSeconds = std::clamp((*request)["StartPositionTicks"].get<double>() / 1e7, 0.0, 359999.0);
            }
            for (const auto* key : {"AudioStreamIndex", "SubtitleStreamIndex"}) {
                if (!request->contains(key) || !(*request)[key].is_number_integer()) continue;
                const int index = (*request)[key].get<int>();
                if (index < -1 || index > 4096) continue;
                if (std::string_view(key) == "AudioStreamIndex") videoOptions.audioIndex = index;
                else videoOptions.subtitleIndex = index;
            }
        }
        diagnostics::log("video", "start_requested", videoOptions.videoBitrate);
        videoStartPaused = false;
        videoFallbackAttempted = false;
        videoReported = false;
        videoFinished = false;
        std::optional<jellyfin::MediaVersion> version;
        if (const auto* current = currentVideoVersion())
            version = *current;
        run(Operation::PrepareVideo, "video/opening"_i18n,
            [connection = session, item = selected, version = std::move(version), options = videoOptions,
             audio = preferences.audio, subtitles = preferences.subtitles](Reply& reply) {
                auto startupOptions = options;
                if (version) {
                    if (const auto index = jellyfin::preferredTextSubtitle(*version, subtitles)) {
                        try {
                            reply.textSubtitle = jellyfin::textSubtitle(connection, item, *version, *index);
                            if (!reply.textSubtitle.empty()) {
                                startupOptions.subtitleIndex = index;
                                startupOptions.separateSubtitle = true;
                            }
                        } catch (const jellyfin::Error& error) {
                            diagnostics::log("video", "text_subtitle_request_failed", error.status);
                        }
                    }
                }
                reply.videoSource = jellyfin::negotiateVideoSource(connection, item, version ? &*version : nullptr,
                                                                  audio, subtitles, startupOptions);
            });
    }

    void sendPlayback(jellyfin::PlaybackEvent event, std::optional<double> lastPosition = {})
    {
        if (!video || !videoStream)
            return;
        if (!offlineName.empty()) {
            try { ClientState::setPosition(offlineName, lastPosition.value_or(video->position()), video->isEnded()); }
            catch (const std::exception&) { diagnostics::log("offline", "progress_save_failed"); }
            nextPlaybackReport = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            return;
        }
        nextPlaybackReport = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        try {
            playbackJob = std::async(std::launch::async,
                [previous = playbackJob, connection = session, item = selected, source = *videoStream,
                 position = lastPosition.value_or(video->position()), paused = video->isPaused(),
                 options = videoOptions, event]() mutable {
                    if (previous.valid())
                        previous.wait();
                    // Completed async states retain their callable. Break the
                    // chain before doing network work, even when reporting fails.
                    previous = {};
                    try {
                        jellyfin::reportVideoPlayback(connection, item, source, event, position, paused, options);
                    } catch (const jellyfin::Error& error) {
                        diagnostics::log("video", "report_failed", error.status);
                    }
                }).share();
        } catch (const std::exception&) {
            diagnostics::log("video", "report_worker_failed");
        }
    }

    void rememberVideoPosition(double position, bool ended)
    {
        lastStoppedVideo = selected.id;
        selected.playbackPositionSeconds = ended ? 0 : position;
        if (ended) {
            selected.played = true;
            selected.progress = 100;
        } else if (const double duration = videoDuration(); duration > 0) {
            selected.progress = static_cast<int>(100 * std::clamp(position / duration, 0.0, 1.0));
        }
        const auto update = [this](std::vector<jellyfin::Item>& items) {
            for (auto& item : items) {
                if (item.id == selected.id) {
                    item.playbackPositionSeconds = selected.playbackPositionSeconds;
                    item.played = selected.played;
                    item.progress = selected.progress;
                }
            }
        };
        update(itemPage.items);
        if (dashboard)
            for (auto* shelf : {&dashboard->resume, &dashboard->nextUp, &dashboard->movies, &dashboard->favorites})
                update(shelf->items);
    }

    void finishVideo(std::optional<double> lastPosition = {})
    {
        if (!videoReported || !video)
            return;
        const double position = lastPosition ? *lastPosition : video->position();
        if (offlineName.empty())
            rememberVideoPosition(position, video->isEnded());
        sendPlayback(jellyfin::PlaybackEvent::Stop, position);
        videoReported = false;
        videoFinished = true;
        refreshAfterPlayback = true;
    }

    void subtitleRequestFailed(const std::string& message = "video/text_subtitle_failed"_i18n)
    {
        auto* dialog = new Dialog(message);
        dialog->addButton("hints/ok"_i18n, [] {});
        dialog->open();
    }

    void finishSubtitleRequest()
    {
        if (!subtitleJob.valid() || subtitleJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        if (requestedSubtitle >= 0 && screen == Screen::Video &&
            !video->isPlaying() && !video->isEnded() && !video->isFailed())
            return;
        const int index = std::exchange(requestedSubtitle, -1);
        try {
            auto text = subtitleJob.get();
            if (index < 0 || screen != Screen::Video || !videoStream)
                return;
            auto options = videoOptions;
            options.subtitleIndex = index;
            options.separateSubtitle = true;
            if (!video->setExternalSubtitle(text)) {
                subtitleRequestFailed();
                return;
            }
            videoOptions = options;
            externalSubtitle = std::move(text);
            if (const auto* version = currentVideoVersion()) {
                const auto track = std::ranges::find(version->subtitles, index, &jellyfin::MediaTrack::index);
                if (track != version->subtitles.end() && !track->language.empty() &&
                    track->language != "und" && track->language.size() <= 64) {
                    preferences.subtitles = track->language;
                    savePreferences();
                }
            }
        } catch (const std::exception&) {
            if (index >= 0 && screen == Screen::Video)
                subtitleRequestFailed();
        }
    }

    void seekVideo(double target)
    {
        if (!video || !videoStream)
            return;
        if (!video->seekTo(target))
            restartVideo(videoOptions, target, video->isPaused());
    }

    bool restartVideo(jellyfin::VideoOptions options, double position, bool paused)
    {
        try {
            options.startSeconds = position;
            if (!offlineName.empty()) {
                if (!video || !videoStream) return false;
                finishVideo();
                if (!video->reload(videoStream->url, "", position, paused, true)) return false;
                videoOptions = options; videoReported = false; videoFinished = false;
                return true;
            }
            auto stream = jellyfin::videoSource(session, selected, currentVideoVersion(),
                                                preferences.audio, preferences.subtitles, options);
            const double lastPosition = video ? video->position() : 0;
            if (!video || !video->reload(stream.url, stream.authorization, position, paused)) {
                diagnostics::log("video", "restart_not_queued");
                return false;
            }
            finishVideo(lastPosition);
            videoFinished = false;
            options.subtitleIndex = stream.subtitleIndex;
            videoStream = std::move(stream);
            videoOptions = options;
            videoStartPaused = paused;
            return true;
        } catch (const jellyfin::Error& error) {
            diagnostics::log("video", "restart_failed", error.status);
            auto* dialog = new Dialog(localizeError(error.what()));
            dialog->addButton("hints/ok"_i18n, [] {});
            dialog->open();
            return false;
        }
    }

    void videoSetting(VideoSetting setting)
    {
        if (!video)
            return;
        if (!offlineName.empty() && setting == VideoSetting::Quality) return;
        if (!offlineName.empty() && (setting == VideoSetting::Audio || setting == VideoSetting::Subtitles)) {
            const bool subtitles = setting == VideoSetting::Subtitles;
            auto tracks = video->tracks(subtitles);
            if (subtitles) tracks.insert(tracks.begin(),{-1,"app/off"_i18n});
            if (tracks.empty()) { subtitleRequestFailed("app/no_tracks"_i18n); return; }
            std::vector<std::string> labels;
            int current = 0;
            for (const auto& [index,name] : tracks) {
                if (index == video->activeTrack(subtitles)) current = labels.size();
                labels.push_back(name);
            }
            auto* menu=new Dropdown(subtitles ? "app/subtitles"_i18n : "app/audio"_i18n,labels,{},current,
                [this,tracks,subtitles](int index) { if(video) video->selectTrack(subtitles,tracks[index].first); });
            Application::pushActivity(new Activity(menu)); return;
        }
        if (setting == VideoSetting::SubtitleDelay) {
            std::vector<std::string> choices;
            for (int i = -40; i <= 40; ++i) choices.push_back(std::to_string(i * 0.25) + " s");
            double current = 0;
            try { current = ClientState::delay(subtitleSession(), selected.id); } catch (const std::exception&) {}
            auto* menu = new Dropdown("video/subtitle_delay"_i18n, choices, {},
                static_cast<int>(std::clamp(std::round(current * 4) + 40, 0.0, 80.0)), [this](int index) {
                    const double delay = (index - 40) * 0.25;
                    if (video) video->setSubtitleDelay(delay);
                    try { ClientState::setDelay(subtitleSession(), selected.id, delay); } catch (const std::exception&) {}
                });
            Application::pushActivity(new Activity(menu)); return;
        }
        if (setting == VideoSetting::Chapters) {
            if (!media || media->chapters.empty()) { subtitleRequestFailed("video/no_chapters"_i18n); return; }
            std::vector<std::string> labels;
            int current = 0;
            for (const auto& chapter : media->chapters) {
                labels.push_back(chapter.name.empty() ? std::to_string(chapter.index + 1) : chapter.name);
                if (chapter.startSeconds <= video->position()) current = static_cast<int>(labels.size()) - 1;
            }
            const auto chapters = media->chapters;
            auto* menu = new Dropdown("video/chapters"_i18n, labels, {}, current, [this, chapters](int index) {
                seekVideo(chapters[index].startSeconds);
            });
            Application::pushActivity(new Activity(menu)); return;
        }
        if (setting == VideoSetting::SkipSegment) {
            for (const auto& segment : segments) {
                if (video->position() >= segment.startSeconds && video->position() < segment.endSeconds) {
                    seekVideo(segment.endSeconds); return;
                }
            }
            subtitleRequestFailed("video/no_segment"_i18n); return;
        }
        if (setting == VideoSetting::NextEpisode) {
            advanceEpisode();
            return;
        }
        if (setting == VideoSetting::Replay) {
            restartVideo(videoOptions, 0, false);
            return;
        }
        if (setting == VideoSetting::Retry) {
            restartVideo(videoOptions, video->position(), false);
            return;
        }
        if (setting == VideoSetting::SeekBack || setting == VideoSetting::SeekForward) {
            const double position = video->position();
            const bool forward = setting == VideoSetting::SeekForward;
            double target = std::max(0.0, position + (forward ? 5 : -5));
            if (const double duration = videoDuration(); duration > 0)
                target = std::min(target, std::max(0.0, duration - 1));
            const double distance = forward ? target - position : position - target;
            if (distance > 0.01) {
                diagnostics::log("video", "seek_requested", static_cast<long>(target));
                seekVideo(target);
            }
            return;
        }

        std::string title;
        std::vector<std::string> labels;
        std::vector<std::optional<int>> values;
        std::optional<int> current;
        const auto* version = currentVideoVersion();
        const bool quality = setting == VideoSetting::Quality;
        const bool subtitles = setting == VideoSetting::Subtitles;
        if (quality) {
            title = "video/quality"_i18n;
            labels = bitrateChoices();
            values.assign(Preferences::videoBitrates.begin(), Preferences::videoBitrates.end());
            current = videoOptions.videoBitrate;
        } else {
            title = subtitles ? "app/subtitles"_i18n : "app/audio"_i18n;
            current = subtitles ? videoOptions.subtitleIndex : videoOptions.audioIndex;
            if (videoStream && videoStream->directPlay && !(subtitles && videoOptions.separateSubtitle)) {
                const int active = video->activeTrack(subtitles);
                if (active >= 0 || subtitles)
                    current = active;
            }
            const auto& language = subtitles ? preferences.subtitles : preferences.audio;
            labels.push_back(language.empty() ? "app/server_default"_i18n
                : language == "off" ? "app/off"_i18n : getStr("video/preferred_track", language));
            values.push_back(subtitles && language == "off" ? std::optional<int>{-1} : std::nullopt);
            if (subtitles && language != "off") {
                labels.push_back("app/off"_i18n);
                values.push_back(-1);
            }
            if (version) {
                for (const auto& track : subtitles ? version->subtitles : version->audio) {
                    if (track.index < 0)
                        continue;
                    labels.push_back(mediaTrackLabel(track));
                    values.push_back(track.index);
                }
            }
        }
        if (setting == VideoSetting::Audio && values.size() == 1) {
            auto* dialog = new Dialog("app/no_tracks"_i18n);
            dialog->addButton("hints/ok"_i18n, [] {});
            dialog->open();
            return;
        }
        const auto selection = std::ranges::find(values, current);
        const int selectedIndex = selection == values.end() ? 0 : static_cast<int>(selection - values.begin());
        auto* menu = new Dropdown(title, labels, {}, selectedIndex,
            [this, values = std::move(values), current, setting](int index) {
            const auto value = values[index];
            if (!video || !videoStream || value == current)
                return;
            auto options = videoOptions;
            if (setting == VideoSetting::Quality) {
                options.videoBitrate = *value;
                diagnostics::log("video", "bitrate_change", *value);
            } else if (setting == VideoSetting::Subtitles) {
                options.subtitleIndex = value;
                diagnostics::log("video", "subtitle_change");
            } else {
                options.audioIndex = value;
                diagnostics::log("video", "audio_change");
            }
            const bool subtitles = setting == VideoSetting::Subtitles;
            bool nativeSubtitleSelected = false;
            if (subtitles) {
                requestedSubtitle = -1;
                options.separateSubtitle = false;
                if (value && *value < 0 && video->clearExternalSubtitle()) {
                    externalSubtitle.clear();
                    videoOptions = options;
                    preferences.subtitles = "off";
                    savePreferences();
                    return;
                }
                if (const auto* version = currentVideoVersion()) {
                    const auto index = value ? value : jellyfin::preferredTextSubtitle(*version, preferences.subtitles);
                    const auto track = index ? std::ranges::find(version->subtitles, *index, &jellyfin::MediaTrack::index)
                                             : version->subtitles.end();
                    if (track != version->subtitles.end()) {
                        nativeSubtitleSelected = videoStream->directPlay && video->selectTrack(true, *index);
                        if (!nativeSubtitleSelected && !jellyfin::isTextSubtitle(*track)) {
                            subtitleRequestFailed("video/subtitle_unavailable_locally"_i18n);
                            return;
                        }
                    }
                    if (track != version->subtitles.end() && !nativeSubtitleSelected) {
                        if (subtitleJob.valid()) {
                            subtitleRequestFailed();
                            return;
                        }
                        try {
                            subtitleJob = std::async(std::launch::async,
                                [connection = session, item = selected, version = *version, index = *index] {
                                    return jellyfin::textSubtitle(connection, item, version, index);
                                });
                            requestedSubtitle = *index;
                        } catch (const std::exception&) {
                            subtitleRequestFailed();
                        }
                        return;
                    }
                }
            }
            const auto localTrack = value ? value :
                subtitles ? videoStream->defaultSubtitleIndex : videoStream->defaultAudioIndex;
            if (nativeSubtitleSelected ||
                (setting != VideoSetting::Quality && localTrack && video->selectTrack(subtitles, *localTrack))) {
                videoOptions = options;
            } else if (!restartVideo(options, video->position(), video->isPaused())) {
                return;
            }
            if (subtitles)
                externalSubtitle.clear();
            if (setting == VideoSetting::Quality) {
                preferences.videoBitrate = *value;
            } else if (value) {
                const bool subtitles = setting == VideoSetting::Subtitles;
                auto& preference = subtitles ? preferences.subtitles : preferences.audio;
                if (subtitles && *value == -1) {
                    preference = "off";
                } else if (const auto* version = currentVideoVersion()) {
                    const auto& tracks = subtitles ? version->subtitles : version->audio;
                    const auto track = std::ranges::find(tracks, *value, &jellyfin::MediaTrack::index);
                    if (track == tracks.end() || track->language.empty() || track->language == "und" ||
                        track->language.size() > 64)
                        return;
                    preference = track->language;
                }
            } else {
                return;
            }
            savePreferences();
        });
        Application::pushActivity(new Activity(menu));
    }

    void back()
    {
        if (job.valid()) {
            if (screen != Screen::Details || operation != Operation::Details)
                return;
            if (detailsCancellation)
                *detailsCancellation = true;
        }
        message.clear();
        dirty = true;
        if (screen == Screen::Video) {
            cancelAutoplay();
            requestedSubtitle = -1;
            finishVideo();
            videoStream.reset();
            screen = offlineName.empty() ? Screen::Details : Screen::Settings;
            if (!offlineName.empty()) { settingsPage = SettingsPage::Downloads; offlineName.clear(); }
            detailsFocus = "play-video";
        } else if (screen == Screen::Music) {
            if (music)
                music->stop();
            if (themeTrack) {
                themeTrack.reset();
                screen = Screen::Browse;
            } else {
                screen = Screen::Details;
                detailsFocus = "play-music";
            }
        } else if (screen == Screen::Details) {
            playEpisodeOnReady = false;
            if (folders.empty()) {
                homeFocus = std::exchange(selectedHomeTile, {});
                screen = Screen::Home;
            } else {
                restoreItem = selected.id;
                screen = Screen::Browse;
            }
        } else if (screen == Screen::Settings || screen == Screen::About) {
            if (screen == Screen::Settings) {
                homeFocus = std::exchange(settingsReturnFocus, {});
                if (homeFocus.empty())
                    homeFocus = "settings";
            } else {
                homeFocus = "about";
            }
            screen = session.token.empty() ? Screen::Login : Screen::Home;
        } else if (screen == Screen::Browse) {
            restoreItem = folders.back().id;
            folders.pop_back();
            if (folders.empty()) {
                homeFocus = selectedHomeTile.empty() ? "library-" + restoreItem : std::exchange(selectedHomeTile, {});
                screen = Screen::Home;
                loadFailed = false;
            } else {
                loadItems();
            }
        }
    }

    Button* button(Box* parent, const std::string& id, const std::string& title,
                   std::function<void()> action, bool primary = false, bool networkAction = false)
    {
        auto* view = new Button();
        view->setId(id);
        view->setText(title);
        view->setMinHeight(48);
        view->setStyle(primary ? &BUTTONSTYLE_PRIMARY : &BUTTONSTYLE_BORDERED);
        view->registerClickAction([this, action = std::move(action)](View*) {
            if (!job.valid())
                action();
            return true;
        });
        if (job.valid() || (networkAction && !networkReady))
            view->setState(ButtonState::DISABLED);
        parent->addView(view);
        return view;
    }

    Button* iconButton(Box* parent, const std::string& id, const std::string& title, const char* glyph,
                       std::function<void()> action, bool primary = false)
    {
        auto* view = button(parent, id, title, std::move(action), primary);
        const int icons = Application::getFont(FONT_MATERIAL_ICONS);
        if (icons >= 0) {
            auto* symbol = static_cast<Label*>(view->getView("aurore/button/label"));
            symbol->setFont(icons);
            symbol->setFontSize(23);
            view->setText(glyph);
            view->setDimensions(48, 48);
            view->setPadding(0);
        }
        view->setAccessibilityLabel(title);
        view->updateActionHint(BUTTON_A, title);
        return view;
    }

    DetailCell* cell(Box* parent, const std::string& id, const std::string& title,
                     const std::string& detail, std::function<void()> action)
    {
        auto* view = new DetailCell();
        view->setId(id);
        view->setText(title);
        view->setDetailText(detail);
        view->title->setSingleLine(true);
        view->detail->setSingleLine(true);
        view->detail->setMaxWidth(550);
        view->addGestureRecognizer(new TapGestureRecognizer(view));
        view->registerClickAction([this, action = std::move(action)](View*) {
            if (!job.valid())
                action();
            return true;
        });
        view->setActionsAvailable(!job.valid());
        parent->addView(view);
        return view;
    }

    Box* row(Box* parent)
    {
        auto* box = new Box(Axis::ROW);
        box->setGap(14);
        parent->addView(box);
        return box;
    }

    Box* scroll(Box* parent, ScrollingBehavior behavior = ScrollingBehavior::CENTERED)
    {
        auto* viewport = new ScrollingFrame();
        viewport->setGrow(1);
        viewport->setShrink(1);
        viewport->setScrollingBehavior(behavior);
        auto* list = new Box(Axis::COLUMN);
        list->setGap(10);
        list->setPadding(8, 12, 12, 8);
        viewport->setContentView(list);
        parent->addView(viewport);
        return list;
    }

    void loginScreen()
    {
        auto* form = new Box(Axis::COLUMN);
        form->setWidth(780);
        form->setMaxWidthPercentage(100);
        form->setAlignSelf(AlignSelf::CENTER);
        form->setMarginTop(16);
        form->setGap(16);
        body->addView(form);

        auto* intro = cadran::kit::top_card(false);
        form->addView(intro);
        auto* introRow = row(intro);
        introRow->setAlignItems(AlignItems::CENTER);
        introRow->addView(cadran::kit::icon("key", 34, "cadran/teal"));
        auto* introText = new Box(Axis::COLUMN);
        introText->setGap(5);
        introRow->addView(introText);
        introText->addView(cadran::kit::display("app/login_title"_i18n, 32));
        introText->addView(cadran::kit::label("app/https_default"_i18n, 17, "cadran/text2"));

        auto* card = new cadran::Card();
        card->setPadding(8, 12, 8, 12);
        form->addView(card);
        auto* address = cell(card, "server", "app/server_address"_i18n, server.empty() ? "app/enter_host"_i18n : server, [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string value) {
                try {
                    auto normalized = jellyfin::serverUrl(std::move(value));
                    if (server != normalized)
                        password.reset();
                    server = std::move(normalized);
                } catch (const jellyfin::Error& error) {
                    server.clear();
                    password.reset();
                    showLoginError(localizeError(error.what()), "server");
                    return;
                }
                message.clear();
                loginError = false;
                dirty = true;
            }, "app/server_prompt"_i18n, "app/server_hint"_i18n, 255, server);
        });
        cadran::List::row(address, "server");

        auto* user = new InputCell();
        user->setId("username");
        user->init("app/username"_i18n, username, [this](std::string value) {
            if (value.find_first_not_of(" \t\r\n") == std::string::npos)
                value.clear();
            if (username != value)
                password.reset();
            username = std::move(value);
            message.clear();
            loginError = false;
            dirty = true;
        }, "app/enter_username"_i18n, "app/username_hint"_i18n, 128);
        user->detail->setSingleLine(true);
        user->detail->setMaxWidth(500);
        user->addGestureRecognizer(new TapGestureRecognizer(user));
        user->setActionsAvailable(!job.valid());
        cadran::List::row(user, "user");
        card->addView(user);

        const std::string passwordValue = !password ? "app/enter_password"_i18n : password->empty() ? "app/no_password"_i18n : "••••••••";
        auto* secret = cell(card, "password", "app/password"_i18n, passwordValue, [this] { editPassword(false); });
        cadran::List::row(secret, "key");
        secret->setAccessibilityValue(password && !password->empty() ? "app/password_entered"_i18n : passwordValue);

        button(form, "offline-library", "app/offline_library"_i18n, [this] {
            settingsPage = SettingsPage::Downloads; screen = Screen::Settings; dirty = true;
        });
        accountButtons(form);
        auto* actions = row(form);
        auto* submit = button(actions, "sign-in", "app/sign_in"_i18n, [this] { signIn(); }, true, true);
        auto* check = button(actions, "check", "app/check_connection"_i18n, [this] { checkConnection(); }, false, true);
        cadran::kit::fit_button(submit);
        cadran::kit::fit_button(check);
        cadran::kit::wrap(actions);

        if (!message.empty() || server.starts_with("http://")) {
            const bool insecure = message.empty();
            const bool busy = job.valid();
            const bool connected = !busy && !loginError && !insecure && operation == Operation::Check;
            const char* color = loginError ? "cadran/coral" : connected ? "cadran/teal" : "cadran/text2";
            auto* notice = cadran::kit::card(false, false);
            notice->setAxis(Axis::ROW);
            notice->setAlignItems(AlignItems::CENTER);
            notice->setPadding(12, 16, 12, 16);
            notice->setGap(10);
            form->addView(notice);
            if (busy) {
                auto* spinner = new ProgressSpinner();
                spinner->setId("login-spinner");
                spinner->setDimensions(22, 22);
                notice->addView(spinner);
            } else {
                notice->addView(cadran::kit::icon(loginError ? "alert" : connected ? "check" : "server", 22, color));
            }
            auto* status = cadran::kit::label(insecure ? "app/http_check"_i18n
                                                       : message, 17, color);
            status->setShrink(1);
            notice->addView(status);
        }

        if (server.empty() || server.starts_with("http://"))
            preferred = address;
        else if (username.empty())
            preferred = user;
        else
            preferred = password ? static_cast<View*>(submit) : secret;
        if (loginFocus)
            preferred = form->getView(std::exchange(loginFocus, nullptr));
    }

    void homeShelf(Box* column, const char* id, const std::string& title, const std::string& empty,
                   const jellyfin::Shelf& shelf)
    {
        const bool gallery = preferences.dashboardStyle == 3;
        auto* section = gallery ? cadran::kit::card(false, false) : new Box(Axis::COLUMN);
        section->setId(std::string("home-shelf-") + id);
        section->setGap(10);
        if (gallery)
            section->setPadding(12);
        column->addView(section);
        section->addView(cadran::kit::display(title, gallery ? 26 : 22));

        if (shelf.items.empty()) {
            section->addView(cadran::kit::label(shelf.unavailable ? "app/shelf_unavailable"_i18n : empty,
                                                16, "cadran/text2"));
            return;
        }
        auto* tiles = row(section);
        for (const auto& item : shelf.items) {
            const std::string tileId = std::string("home-") + id + "-" + item.id;
            const auto subtitle = !item.seriesName.empty() ? item.seriesName :
                item.year ? std::to_string(item.year) : itemKind(item);
            auto* tile = posters.add(tiles, item, subtitle, [this, item, tileId](View*) {
                if (!job.valid()) {
                    selectedHomeTile = tileId;
                    openTitle(item);
                }
                return true;
            }, true);
            tile->setId(tileId);
        }
    }

    View* dashboardRailItem(Box* parent, const std::string& id, const std::string& title,
                            const char* icon, std::function<void()> action)
    {
        if (!preferences.sidebarCollapsed) {
            auto* view = cell(parent, id, title, "", std::move(action));
            cadran::List::row(view, icon);
            view->setHeight(38);
            view->title->setFontSize(16);
            return view;
        }

        auto* view = new Box(Axis::ROW);
        view->setId(id);
        view->setHeight(42);
        view->setShrink(0);
        view->setAlignItems(AlignItems::CENTER);
        view->setJustifyContent(JustifyContent::CENTER);
        view->setHighlightCornerRadius(10);
        view->setFocusable(true);
        view->setAccessibilityRole(AccessibilityRole::BUTTON);
        view->setAccessibilityLabel(title);
        view->addView(cadran::kit::icon(icon, 22));
        view->addGestureRecognizer(new TapGestureRecognizer(view));
        view->registerClickAction([this, action = std::move(action)](View*) {
            if (!job.valid())
                action();
            return true;
        });
        view->setActionsAvailable(!job.valid());
        view->getFocusEvent()->subscribe([this, title](View*) {
            if (railCaption)
                railCaption->setText(title);
        });
        view->getFocusLostEvent()->subscribe([this](View*) {
            if (railCaption)
                railCaption->setText("");
        });
        parent->addView(view);
        return view;
    }

    void dashboardProfile(Box* rail)
    {
        const bool compact = preferences.sidebarCollapsed;
        auto* brand = row(rail);
        brand->setAlignItems(AlignItems::CENTER);
        brand->setGap(4);
        if (compact) {
            brand->setJustifyContent(JustifyContent::CENTER);
        } else {
            auto* name = cadran::kit::display("Jellyfin NX", 17);
            name->setGrow(1);
            brand->addView(name);
        }
        auto* appVersion = cadran::kit::label(std::string("v") + AppVersion, 13, "cadran/text2");
        appVersion->setId("dashboard-app-version");
        appVersion->setSingleLine(true);
        brand->addView(appVersion);

        auto* profile = row(rail);
        profile->setId("dashboard-profile");
        profile->setGap(10);
        if (compact) {
            profile->setJustifyContent(JustifyContent::CENTER);
        } else {
            profile->setPadding(8);
            profile->setCornerRadius(10);
            profile->setThemeColor("backgroundColor", "cadran/surf2");
        }
        profile->setAlignItems(AlignItems::CENTER);
        auto* avatar = new Image();
        avatar->setId("profile-avatar");
        avatar->setDimensions(42, 42);
        avatar->setShrink(0);
        avatar->setCornerRadius(21);
        avatar->setScalingType(ImageScalingType::FILL);
        if (dashboard && PosterGallery::loadImage(avatar, dashboard->avatar, 2048)) {
            profile->addView(avatar);
        } else {
            delete avatar;
            auto* fallback = new Box(Axis::COLUMN);
            fallback->setDimensions(42, 42);
            fallback->setShrink(0);
            fallback->setCornerRadius(21);
            fallback->setThemeColor("backgroundColor", "cadran/surf2");
            fallback->setAlignItems(AlignItems::CENTER);
            fallback->setJustifyContent(JustifyContent::CENTER);
            fallback->addView(cadran::kit::icon("user", 23, "cadran/teal"));
            profile->addView(fallback);
        }

        if (compact)
            return;

        auto* identity = new Box(Axis::COLUMN);
        identity->setGrow(1);
        identity->setShrink(1);
        profile->addView(identity);
        auto* profileName = label(identity, username, 18);
        profileName->setId("dashboard-profile-name");
        profileName->setSingleLine(true);
        auto* serverRow = row(identity);
        serverRow->setMarginTop(12);
        serverRow->setGap(5);
        serverRow->setAlignItems(AlignItems::CENTER);
        serverRow->addView(cadran::kit::icon("server", 15, "cadran/text2"));
        auto address = session.server;
        if (const auto scheme = address.find("://"); scheme != std::string::npos)
            address.erase(0, scheme + 3);
        auto* serverName = cadran::kit::label(dashboard && !dashboard->serverName.empty() ? dashboard->serverName : address,
                                             15, "cadran/text2");
        serverName->setId("dashboard-server-name");
        serverName->setShrink(1);
        serverName->setSingleLine(true);
        serverRow->addView(serverName);
        if (dashboard && !dashboard->serverVersion.empty()) {
            auto* serverVersion = cadran::kit::label("Jellyfin " + dashboard->serverVersion, 13, "cadran/text2");
            serverVersion->setId("dashboard-server-version");
            serverVersion->setSingleLine(true);
            identity->addView(serverVersion);
        }
    }

    void heroBackdrop(Box* tile, const jellyfin::Item& item, const std::string& id)
    {
        posters.addBackdrop(tile, item, id);
        auto* shade = new Box(Axis::COLUMN);
        shade->setPositionType(PositionType::ABSOLUTE);
        shade->setPositionTop(0);
        shade->setPositionBottom(0);
        shade->setPositionLeft(0);
        shade->setPositionRight(0);
        shade->setCornerRadius(12);
        shade->setBackgroundLinearGradient(nvgRGBA(9, 13, 25, 250), nvgRGBA(9, 13, 25, 82),
                                           ViewBackground::HORIZONTAL_LINEAR);
        tile->addView(shade);
    }

    void homeMovieCarousel(Box* shelves, const std::vector<jellyfin::Item>& movies)
    {
        if (movies.empty())
            return;
        const bool spotlight = preferences.dashboardStyle == 2;
        const bool cinematic = preferences.dashboardStyle != 0;
        auto* carousel = spotlight ? new Box(Axis::COLUMN) : cadran::kit::card(false, false);
        carousel->setId("home-movie-carousel");
        carousel->setPadding(spotlight ? 0 : 10, spotlight ? 0 : 14, spotlight ? 0 : 12, spotlight ? 0 : 14);
        carousel->setGap(6);
        shelves->addView(carousel);

        auto active = std::ranges::find(movies, featuredMovie, &jellyfin::Item::id);
        if (active == movies.end())
            active = movies.begin();
        featuredMovie = active->id;

        auto* header = row(carousel);
        header->setAlignItems(AlignItems::CENTER);
        auto* headline = cadran::kit::display("app/featured_movies"_i18n, 22);
        headline->setGrow(1);
        header->addView(headline);
        auto* position = label(header, "", 16);
        position->setId("home-featured-position");

        std::vector<Box*> slides;
        for (const auto& item : movies) {
            auto* tile = new Box(Axis::ROW);
            tile->setId("home-featured-" + item.id);
            tile->setFocusable(true);
            tile->setAccessibilityRole(AccessibilityRole::BUTTON);
            tile->setAccessibilityLabel(item.name);
            tile->setCornerRadius(12);
            tile->setHighlightCornerRadius(12);
            tile->setHideHighlightBackground(true);
            tile->setClipsToBounds(true);
            tile->setThemeColor("backgroundColor", "cadran/surf2");
            tile->setAlignItems(spotlight ? AlignItems::FLEX_END : AlignItems::CENTER);
            tile->setPadding(spotlight ? 24 : 12);
            tile->setGap(18);
            tile->setVisibility(item.id == featuredMovie ? Visibility::VISIBLE : Visibility::GONE);
            carousel->addView(tile);
            slides.push_back(tile);

            if (cinematic) {
                tile->setHeight(spotlight ? 324 : preferences.dashboardStyle == 3 ? 196 : 246);
                heroBackdrop(tile, item, "featured-backdrop-" + item.id);
            }
            if (!spotlight || item.backdropTag.empty()) {
                const bool largePoster = preferences.dashboardStyle == 1;
                posters.addArtwork(tile, item, largePoster ? 126 : 104, largePoster ? 186 : 151,
                                   "featured-poster-" + item.id, tile);
            }
            auto* copy = new Box(Axis::COLUMN);
            copy->setWidth(0);
            copy->setGrow(1);
            copy->setGap(5);
            if (spotlight)
                copy->setMaxWidthPercentage(72);
            tile->addView(copy);
            const auto text = [copy, cinematic](const std::string& value, float size, bool title) {
                auto* view = title ? cadran::kit::display(value, size) : cadran::kit::label(value, size, "cadran/text2");
                if (cinematic)
                    view->setTextColor(title ? nvgRGB(255, 255, 255) : nvgRGB(224, 230, 240));
                copy->addView(view);
                return view;
            };
            if (item.year)
                text(std::to_string(item.year), 16, false);
            text(item.name, spotlight ? 42 : cinematic ? 32 : 27, true)->setSingleLine(true);
            if (!item.overview.empty()) {
                auto* summary = text(item.overview, 18, false);
                summary->setMaxHeight(51);
                summary->setClipsToBounds(true);
            }
            text("app/view_details"_i18n, 16, false);
            tile->addGestureRecognizer(new TapGestureRecognizer(tile));
            tile->registerClickAction([this, item, tile](View*) {
                if (!job.valid()) {
                    selectedHomeTile = tile->getId();
                    openTitle(item);
                }
                return true;
            });
        }

        const auto displayPosition = [position, count = slides.size()](size_t index) {
            position->setText(std::to_string(index + 1) + " / " + std::to_string(count));
            position->setAccessibilityLabel(getStr("app/featured_position", index + 1, count));
        };
        const size_t activeIndex = active - movies.begin();
        displayPosition(activeIndex);
        if (slides.size() < 2)
            return;
        const auto move = [this, slides, displayPosition](int delta, bool focusSlide) {
            if (job.valid())
                return false;
            const auto previous = std::ranges::find_if(slides, [](View* view) {
                return view->getVisibility() == Visibility::VISIBLE;
            });
            const int index = static_cast<int>(previous - slides.begin());
            const int count = static_cast<int>(slides.size());
            const int next = (index + count + delta) % count;
            slides[index]->setVisibility(Visibility::GONE);
            slides[next]->setVisibility(Visibility::VISIBLE);
            featuredMovie = slides[next]->getId().substr(sizeof("home-featured-") - 1);
            displayPosition(next);
            if (focusSlide)
                Application::giveFocus(slides[next]);
            return true;
        };
        auto* prev = button(header, "home-featured-prev", "‹", [move] { move(-1, false); });
        auto* next = button(header, "home-featured-next", "›", [move] { move(1, false); });
        prev->setAccessibilityLabel("app/featured_previous"_i18n);
        next->setAccessibilityLabel("app/featured_next"_i18n);
        for (size_t i = 0; i < slides.size(); ++i) {
            slides[i]->registerAction("", BUTTON_NAV_RIGHT, [move](View*) { return move(1, true); }, true);
            if (i > 0)
                slides[i]->registerAction("", BUTTON_NAV_LEFT, [move](View*) { return move(-1, true); }, true);
        }
    }

    void homeScreen()
    {
        auto* layout = row(body);
        layout->setGrow(1);
        layout->setAlignItems(AlignItems::STRETCH);
        layout->setGap(24);

        auto* rail = cadran::kit::card(false, false);
        const bool compact = preferences.sidebarCollapsed;
        rail->setId("dashboard-sidebar");
        rail->setAccessibilityLabel("app/dashboard_sidebar"_i18n);
        rail->setWidth(compact ? 74 : 262);
        rail->setShrink(0);
        rail->setPadding(10, compact ? 8 : 12, 12, compact ? 8 : 12);
        rail->setGap(compact ? 5 : 8);
        layout->addView(rail);

        dashboardProfile(rail);

        if (!compact) {
            auto* title = cadran::kit::label("app/libraries"_i18n, 15, "cadran/text2");
            cadran::kit::set_kicker(title, "app/libraries"_i18n);
            rail->addView(title);
        }
        auto* libraries = scroll(rail);
        libraries->getParent()->setAccessibilityLabel("app/libraries"_i18n);
        libraries->getParent()->setFocusable(!libraryPage.items.empty());
        libraries->setPadding(4, compact ? 2 : 8, 4, compact ? 2 : 4);
        libraries->setGap(0);
        View* lastLibrary = nullptr;
        const auto addLibrary = [this, libraries, &lastLibrary](const jellyfin::Item& item) {
            auto* tile = dashboardRailItem(libraries, "library-" + item.id, item.name, libraryIcon(item), [this, item] {
                selectedHomeTile.clear();
                openFolder(item);
            });
            if (!preferred || item.id == restoreItem)
                preferred = tile;
            if (lastLibrary) {
                lastLibrary->setCustomNavigationRoute(FocusDirection::DOWN, tile);
                tile->setCustomNavigationRoute(FocusDirection::UP, lastLibrary);
            }
            lastLibrary = tile;
        };
        if (preferences.groupLibraries) {
            std::map<std::string, std::vector<const jellyfin::Item*>> groups;
            for (const auto& item : libraryPage.items) {
                const auto kind = itemKind(item);
                groups[kind == "app/library"_i18n ? "app/other_libraries"_i18n : kind].push_back(&item);
            }
            for (const auto& [name, items] : groups) {
                if (!compact)
                    libraries->addView(cadran::kit::label(name, 14, "cadran/text2"));
                for (const auto* item : items)
                    addLibrary(*item);
            }
        } else {
            for (const auto& item : libraryPage.items)
                addLibrary(item);
        }
        restoreItem.clear();

        auto* settings = dashboardRailItem(rail, "settings", "app/settings"_i18n, "settings", [this] { openSettings(); });
        auto* about = dashboardRailItem(rail, "about", "app/about"_i18n, "info", [this] {
            message.clear();
            screen = Screen::About;
            dirty = true;
        });
        if (lastLibrary) {
            lastLibrary->setCustomNavigationRoute(FocusDirection::DOWN, settings);
            settings->setCustomNavigationRoute(FocusDirection::UP, lastLibrary);
        } else if (!preferred) {
            preferred = settings;
        }
        settings->setCustomNavigationRoute(FocusDirection::DOWN, about);
        about->setCustomNavigationRoute(FocusDirection::UP, settings);
        auto* dashboardPane = new Box(Axis::COLUMN);
        dashboardPane->setGrow(1);
        dashboardPane->setShrink(1);
        dashboardPane->setGap(12);
        layout->addView(dashboardPane);
        auto* heading = row(dashboardPane);
        heading->setJustifyContent(JustifyContent::SPACE_BETWEEN);
        heading->setAlignItems(AlignItems::CENTER);
        heading->addView(cadran::kit::display("app/home"_i18n, 32));
        if (compact) {
            railCaption = cadran::kit::label("", 17, "cadran/text2");
            railCaption->setId("sidebar-caption");
            railCaption->setGrow(1);
            railCaption->setShrink(1);
            railCaption->setSingleLine(true);
            heading->addView(railCaption);
        }
        auto* actions = row(heading);
        iconButton(actions, "dashboard-search", "app/search"_i18n, "\uE8B6", [this] { searchDashboard(); });
        iconButton(actions, "refresh", loadFailed ? "app/retry"_i18n : "app/refresh"_i18n, "\uE5D5", [this] { loadLibraries(); });

        if (!saveWarning.empty())
            label(dashboardPane, saveWarning, 17);
        if (!message.empty())
            label(dashboardPane, message, 17);
        if (!dashboardNotice.empty())
            label(dashboardPane, dashboardNotice, 17);
        if (availableUpdate && preferences.automaticUpdates)
            label(dashboardPane, getStr("app/update_available", availableUpdate->version), 17);
        if (!dashboard) {
            if (homeJob.valid())
                label(dashboardPane, "app/loading_shelves"_i18n, 17);
            else if (!job.valid() && !loadFailed && dashboardNotice.empty())
                label(dashboardPane, "app/no_titles"_i18n, 17);
        } else {
            dashboardPane->setDefaultFocusedIndex(static_cast<int>(dashboardPane->getChildren().size()));
            auto* shelves = scroll(dashboardPane);
            shelves->getParent()->setAccessibilityLabel("app/home_shelves"_i18n);
            shelves->setPadding(8, 8, 16, 8);
            shelves->setGap(24);
            posters.setViewport(static_cast<ScrollingFrame*>(shelves->getParent()), true);
            const bool gallery = preferences.dashboardStyle == 3;
            const auto latest = [this, shelves] {
                if (preferences.dashboardSections & 8) {
                    homeShelf(shelves, "recent-movies", "app/recent_movies"_i18n, "app/recent_movies_empty"_i18n, dashboard->movies);
                    homeShelf(shelves, "recent-series", "app/recent_series"_i18n, "app/recent_series_empty"_i18n, dashboard->series);
                }
            };
            if (gallery)
                latest();
            else if (preferences.dashboardSections & 1)
                homeMovieCarousel(shelves, dashboard->movies.items);
            if (preferences.dashboardSections & 2)
                homeShelf(shelves, "resume", "app/continue_watching"_i18n, "app/continue_empty"_i18n, dashboard->resume);
            if (preferences.dashboardSections & 4)
                homeShelf(shelves, "next-up", "app/next_up"_i18n, "app/next_up_empty"_i18n, dashboard->nextUp);
            if (!gallery)
                latest();
            else if (preferences.dashboardSections & 1)
                homeMovieCarousel(shelves, dashboard->movies.items);
            if (preferences.dashboardSections == 0)
                label(shelves, "app/dashboard_empty"_i18n, 18);
        }

        if (!homeFocus.empty()) {
            if (auto* restored = body->getView(homeFocus))
                preferred = restored;
            homeFocus.clear();
        }
    }

    void itemAction(const jellyfin::Item& item, bool favorite)
    {
        run(Operation::ItemAction, "app/updating_title"_i18n, [connection = session, item, favorite](Reply& reply) {
            auto updated = item;
            if (favorite) {
                jellyfin::setFavorite(connection, item, !item.favorite);
                updated.favorite = !item.favorite;
            } else {
                jellyfin::setPlayed(connection, item, !item.played);
                updated.played = !item.played;
                updated.unwatched = -1;
                updated.playbackPositionSeconds = 0;
                updated.progress = 0;
            }
            reply.item = std::move(updated);
        });
    }

    void titleActions(Box* actions, const jellyfin::Item& item, const jellyfin::MediaDetails* info)
    {
        if (info && info->trailerUrl.starts_with("https://")) {
            iconButton(actions, "trailer", "app/trailer"_i18n, "\uE02C", [url = info->trailerUrl] {
                auto* panel = new Box(Axis::COLUMN);
                panel->setAlignItems(AlignItems::CENTER);
                panel->setJustifyContent(JustifyContent::CENTER);
                panel->addView(cadran::kit::qr(url, 250, "app/trailer"_i18n, "app/trailer_scan"_i18n, 430));
                // Keep focus inside this activity so B reaches its back action.
                auto* back = new Button();
                back->setId("trailer-back");
                back->setText("app/back"_i18n);
                back->setWidth(250);
                back->registerClickAction([](View*) {
                    Application::popActivity();
                    return true;
                });
                panel->addView(back);
                auto* page = new AppletFrame(panel);
                page->setTitle("app/trailer"_i18n);
                page->registerAction("app/back"_i18n, BUTTON_B, [](View*) {
                    Application::popActivity();
                    return true;
                });
                Application::pushActivity(new Activity(page));
            });
        }
        iconButton(actions, "watched", item.played ? "app/mark_unwatched"_i18n : "app/mark_watched"_i18n,
                   "\uE876", [this, item] { itemAction(item, false); }, item.played);
        iconButton(actions, "favorite", item.favorite ? "app/remove_favorite"_i18n : "app/add_favorite"_i18n,
                   item.favorite ? "\uE87D" : "\uE87E", [this, item] { itemAction(item, true); });
    }

    void peoplePanel(Box* list, const jellyfin::MediaDetails& details, bool actors)
    {
        Box* people = nullptr;
        int count = 0;
        for (const auto& person : details.people) {
            const bool cast = person.type == "Actor" || person.type == "GuestStar";
            if (cast != actors)
                continue;
            if (count == 0)
                list->addView(cadran::kit::display(actors ? "app/cast"_i18n : "app/crew"_i18n, 22));
            if (count % 7 == 0)
                people = row(list);
            auto* entry = new Box(Axis::COLUMN);
            entry->setWidth(128);
            entry->setGap(4);
            people->addView(entry);
            if (count < 14) {
                jellyfin::Item portrait;
                portrait.id = person.id;
                portrait.posterTag = person.posterTag;
                posters.addArtwork(entry, portrait, 110, 118, "person-" + person.id);
            }
            entry->addView(cadran::kit::label(person.name, 16));
            if (!person.role.empty() || !cast)
                entry->addView(cadran::kit::label(person.role.empty() ? person.type : person.role, 14, "cadran/text2"));
            ++count;
        }
    }

    void seriesHeader(Box* list, const Folder& folder)
    {
        auto* hero = cadran::kit::top_card(false);
        hero->setClipsToBounds(true);
        hero->setGap(10);
        list->addView(hero);
        heroBackdrop(hero, folder.owner, "series-backdrop");
        auto* feature = row(hero);
        feature->setAlignItems(AlignItems::CENTER);
        posters.addArtwork(feature, folder.owner, 126, 182, "series-poster");
        auto* text = new Box(Axis::COLUMN);
        text->setGrow(1);
        text->setWidth(0);
        text->setGap(8);
        feature->addView(text);
        auto* title = cadran::kit::display(folder.title, 36);
        title->setTextColor(nvgRGB(255, 255, 255));
        text->addView(title);
        if (folder.series)
            text->addView(seriesMetadata(*folder.series, folder.owner));
        const auto& synopsis = folder.series && !folder.series->overview.empty() ? folder.series->overview : folder.owner.overview;
        if (!synopsis.empty()) {
            auto* description = label(text, synopsis, 18);
            description->setTextColor(nvgRGB(222, 231, 245));
            description->setMaxHeight(82);
            description->setClipsToBounds(true);
        }
        auto* actions = row(list);
        titleActions(actions, folder.owner, folder.series ? &*folder.series : nullptr);
        iconButton(actions, "theme-song", "app/theme_song"_i18n, "\uE405", [this, item = folder.owner] {
            run(Operation::ThemeSong, "app/loading_theme_song"_i18n, [connection = session, item](Reply& reply) {
                reply.item = jellyfin::themeSong(connection, item);
            });
        });
        list->addView(cadran::kit::display("app/seasons"_i18n, 24));
    }

    Label* seriesMetadata(const jellyfin::MediaDetails& info, const jellyfin::Item& item)
    {
        auto* view = new Label();
        view->setFontSize(17);
        std::string metadata;
        const auto append = [&metadata](const std::string& value) {
            if (!value.empty())
                metadata += (metadata.empty() ? "" : " · ") + value;
        };
        if (const int year = info.year ? info.year : item.year)
            append(std::to_string(year));
        append(info.officialRating);
        if (info.communityRating)
            append(getStr("app/community_rating", *info.communityRating));
        if (item.unwatched >= 0)
            append(getStr("app/unwatched_count", item.unwatched));
        view->setText(metadata);
        view->setTextColor(nvgRGB(222, 231, 245));
        return view;
    }

    Box* episodeRow(Box* list, const jellyfin::Item& item)
    {
        auto* entry = cadran::kit::card(true, false);
        entry->setAxis(Axis::ROW);
        entry->setId("item-" + item.id);
        entry->setHeight(110);
        entry->setPadding(10, 12, 10, 12);
        entry->setGap(14);
        entry->setAlignItems(AlignItems::CENTER);
        const auto seen = item.played ? "app/watched"_i18n : "app/unwatched"_i18n;
        entry->setAccessibilityLabel(item.name + ", " + seen);
        entry->addGestureRecognizer(new TapGestureRecognizer(entry));
        entry->registerClickAction([this, item](View*) {
            if (!job.valid())
                openTitle(item);
            return true;
        });
        entry->updateActionHint(BUTTON_A, "app/view_details"_i18n);
        list->addView(entry);
        auto thumbnail = item;
        if (!item.thumbnailTag.empty()) {
            thumbnail.posterId = item.id;
            thumbnail.posterTag = item.thumbnailTag;
        }
        posters.addArtwork(entry, thumbnail, 152, 86, "episode-thumbnail-" + item.id, entry);
        auto* copy = new Box(Axis::COLUMN);
        copy->setWidth(0);
        copy->setGrow(1);
        copy->setGap(4);
        entry->addView(copy);
        const auto title = item.episodeNumber >= 0 ? getStr("app/episode_title", item.episodeNumber, item.name) : item.name;
        label(copy, title, 20)->setSingleLine(true);
        if (!item.overview.empty()) {
            auto* synopsis = cadran::kit::label(item.overview, 17, "cadran/text2");
            synopsis->setMaxHeight(48);
            synopsis->setClipsToBounds(true);
            copy->addView(synopsis);
        }
        entry->addView(cadran::kit::pill(seen, item.played ? "cadran/teal" : "cadran/text3"));
        return entry;
    }

    void browseScreen()
    {
        const auto& folder = folders.back();
        if (folders.size() > 1) {
            std::string path = "app/libraries"_i18n;
            for (size_t i = 0; i + 1 < folders.size(); ++i)
                path += "  ›  " + folders[i].title;
            label(body, path, 16)->setSingleLine(true);
        }
        const bool series = folder.owner.type == "Series" && folder.query.empty();
        const bool season = folder.owner.type == "Season" && folder.query.empty();
        const bool movies = folder.owner.collection == "movies";
        auto* header = row(body);
        header->setAlignItems(AlignItems::CENTER);
        if (!series) {
            auto* title = cadran::kit::display(folder.title, 29);
            title->setGrow(1);
            title->setShrink(1);
            title->setSingleLine(true);
            header->addView(title);
        }
        auto* actions = series ? header : row(header);
        auto* searchButton = iconButton(actions, "search", folder.query.empty() ? "app/search"_i18n : "app/edit_search"_i18n,
                                        "\uE8B6", [this] {
            Application::getPlatform()->getImeManager()->openForText([this](std::string query) {
                search(std::move(query));
            }, getStr("app/search_folder", folders.back().title), "app/search_hint"_i18n,
            96, folders.back().query);
        });
        iconButton(actions, "sort", "app/sort_by"_i18n, "\uE164", [this] { sortLibrary(); });
        if (!folder.query.empty())
            iconButton(actions, "clear-search", "app/clear_search"_i18n, "\uE14C", [this] { search({}); });
        if (loadFailed)
            preferred = iconButton(actions, "retry", "app/retry"_i18n, "\uE5D5", [this] { loadItems(); }, true);
        if (canTurnPage(-1))
            iconButton(actions, "previous", "app/previous_page"_i18n, "\uE5CB", [this] { turnPage(-1); });
        if (canTurnPage(1))
            iconButton(actions, "next", "app/next_page"_i18n, "\uE5CC", [this] { turnPage(1); });
        if (!folder.query.empty())
            label(body, getStr("app/search_results", folder.query), 18)->setSingleLine(true);
        if (!message.empty())
            label(body, message);
        auto* list = scroll(body);
        list->setGap(PosterGallery::Gap);
        const int columns = movies ? 7 : PosterGallery::Columns;
        posters.setViewport(static_cast<ScrollingFrame*>(list->getParent()), series, season ? 1 : columns,
                            season ? 124 : movies ? 280 : 306);
        if (series)
            seriesHeader(list, folder);
        if (itemPage.items.empty()) {
            if (!job.valid() && !loadFailed) {
                label(list, folder.query.empty() ? "app/empty_page"_i18n : "app/no_matches"_i18n);
                preferred = searchButton;
            }
        } else {
            label(list, getStr("app/item_range", folder.start + 1,
                        folder.start + static_cast<int>(itemPage.items.size()), itemPage.total), 16);
            Box* posterRow = nullptr;
            for (size_t i = 0; i < itemPage.items.size(); ++i) {
                const auto& item = itemPage.items[i];
                View* view;
                if (season) {
                    view = episodeRow(list, item);
                } else {
                    if (i % columns == 0)
                        posterRow = row(list);
                    const auto kind = itemKind(item);
                    const auto detail = item.year ? kind + "  ·  " + std::to_string(item.year) : kind;
                    view = posters.add(posterRow, item, detail, [this, item](View*) {
                        if (!job.valid())
                            openTitle(item);
                        return true;
                    }, false, movies);
                }
                if (!preferred || item.id == restoreItem)
                    preferred = view;
            }
        }
        if (series && folder.series) {
            peoplePanel(list, *folder.series, true);
            peoplePanel(list, *folder.series, false);
        }
        if (series && restoreItem.empty())
            preferred = searchButton;
        if (!itemPage.items.empty() || !job.valid())
            restoreItem.clear();
    }

    void detailsScreen()
    {
        const bool video = isVideo(selected);
        const bool audio = selected.type == "Audio";
        const auto releaseYear = selected.year ? selected.year : media ? media->year : 0;
        const auto year = releaseYear ? " · " + std::to_string(releaseYear) : "";
        if (!video) {
            label(body, selected.name, 34)->setSingleLine(true);
            label(body, itemKind(selected) + year);
            if (audio) {
                auto* actions = row(body);
                preferred = iconButton(actions, "play-music", "app/play"_i18n, "\uE037",
                                       [this] { prepareMusic(); }, true);
                downloadButton(actions);
            }
            auto* list = scroll(body, ScrollingBehavior::NATURAL);
            label(list, selected.overview.empty() ? "app/no_description"_i18n : selected.overview);
        } else {
            videoDetails(year);
        }
        const auto focus = std::exchange(detailsFocus, {});
        if (!focus.empty())
            if (auto* restored = body->getView(focus); restored && restored->getDefaultFocus())
                preferred = restored;
    }

    void downloadButton(Box* actions)
    {
        const bool video = isVideo(selected);
        auto* download = iconButton(actions, "download", video ? "app/download"_i18n : "app/download_original"_i18n,
                                    "\uE2C4", [this, video] {
            detailsFocus = "download";
            if (!video) {
                startDownload();
                return;
            }
            std::vector<std::string> qualities{"app/download_original"_i18n, "app/download_1080"_i18n, "app/download_720"_i18n};
            Application::pushActivity(new Activity(new Dropdown("app/download_quality"_i18n, qualities, [this](int index) {
                startDownload(static_cast<jellyfin::DownloadQuality>(index));
            })));
        });
        if (downloadJob.valid())
            download->setState(ButtonState::DISABLED);
    }

    void videoDetails(const std::string& year)
    {
        auto* hero = cadran::kit::top_card(false);
        hero->setId("detail-hero");
        hero->setPadding(18);
        body->addView(hero);
        auto* heading = row(hero);
        heading->setGap(24);
        heading->setAlignItems(AlignItems::CENTER);
        if (selected.type == "Episode") {
            auto thumbnail = selected;
            if (!thumbnail.thumbnailTag.empty()) {
                thumbnail.posterId = selected.id;
                thumbnail.posterTag = selected.thumbnailTag;
            }
            posters.addArtwork(heading, thumbnail, 240, 135, "episode-detail-thumbnail")->setId("detail-art");
        } else {
            posters.addArtwork(heading, selected, 138, 194, "detail-poster")->setId("detail-art");
        }

        auto* info = new Box(Axis::COLUMN);
        info->setWidth(0);
        info->setGrow(1);
        info->setGap(10);
        heading->addView(info);

        std::string context = itemKind(selected) + year;
        if (media && media->runtimeMinutes) {
            const int minutes = *media->runtimeMinutes;
            context += minutes >= 60 ? " · " + std::to_string(minutes / 60) + "h " : " · ";
            context += std::to_string(minutes % 60) + "m";
        }
        info->addView(cadran::kit::label(context, 17, "cadran/text2"));
        auto* title = cadran::kit::display(selected.name, 42);
        title->setId("detail-title");
        title->setSingleLine(true);
        title->setShrinkToFit(true);
        title->setShrinkToFitMin(28);
        info->addView(title);
        if (media && !media->originalTitle.empty() && media->originalTitle != selected.name)
            info->addView(cadran::kit::label(media->originalTitle, 18, "cadran/text2"));
        if (media && (!media->officialRating.empty() || media->communityRating)) {
            auto rating = media->officialRating;
            if (media->communityRating)
                rating += (rating.empty() ? "" : " · ") + getStr("app/community_rating", *media->communityRating);
            info->addView(cadran::kit::label(rating, 17, "cadran/text2"));
        }
        if (selected.type == "Episode") {
            auto series = media && !media->seriesName.empty() ? media->seriesName : selected.seriesName;
            if (media && (media->seasonNumber || media->episodeNumber)) {
                if (!series.empty())
                    series += " · ";
                if (media->seasonNumber)
                    series += getStr("app/season_number", *media->seasonNumber);
                if (media->episodeNumber)
                    series += getStr(media->seasonNumber ? "app/season_episode" : "app/episode_number", *media->episodeNumber);
            }
            if (!series.empty())
                info->addView(cadran::kit::label(series, 19, "cadran/text2"));
        }
        auto* actions = row(info);
        actions->setMarginTop(8);
        auto* play = button(actions, "play-video", "app/play"_i18n, [this] { playVideo(); }, true);
        play->updateActionHint(BUTTON_A, "app/play"_i18n);
        if (job.valid())
            play->setState(ButtonState::DISABLED);
        if (nextEpisode)
            iconButton(actions, "next-episode", "video/next_episode"_i18n, "\uE044", [this] { advanceEpisode(); });
        downloadButton(actions);
        if (media && !media->versions.empty()) {
            const auto& version = media->versions[mediaVersion];
            trackChoice(actions, "audio-language", "app/audio"_i18n, version.audio, preferences.audio, false);
            trackChoice(actions, "subtitle-language", "app/subtitles"_i18n, version.subtitles, preferences.subtitles, true);
        }

        if (media)
            titleActions(actions, selected, &*media);

        auto* tabs = row(body);
        const auto tab = [this, tabs](const char* id, const std::string& text, bool showMedia) {
            auto* view = button(tabs, id, text, [this, id, showMedia] {
                if (showMediaDetails != showMedia) {
                    showMediaDetails = showMedia;
                    detailsFocus = id;
                    dirty = true;
                }
            }, showMediaDetails == showMedia);
            if (showMediaDetails == showMedia)
                preferred = view;
        };
        tab("details-overview", "app/overview"_i18n, false);
        tab("details-media", "app/media_tracks"_i18n, true);
        if (!showMediaDetails)
            preferred = play;

        auto* list = scroll(body, ScrollingBehavior::NATURAL);
        list->setPadding(2, 12, 12, 2);
        auto* viewport = static_cast<ScrollingFrame*>(list->getParent());
        viewport->setAccessibilityLabel(showMediaDetails ? "app/media_tracks_a11y"_i18n : "app/overview_a11y"_i18n);
        viewport->registerAction("", BUTTON_NAV_UP, [viewport](View*) {
            if (Application::getCurrentFocus() != viewport || viewport->getContentOffsetY() <= 0.01f)
                return false;
            viewport->setContentOffsetY(0, false);
            return true;
        }, true);
        if (showMediaDetails) {
            if (media && !media->versions.empty())
                mediaPanel(list);
            else if (media)
                list->addView(cadran::kit::label("app/missing_media_info"_i18n, 19, "cadran/text2"));
        } else {
            auto* panels = row(list);
            panels->setAlignItems(AlignItems::FLEX_START);
            auto* summary = cadran::kit::card(false, true);
            summary->setGap(8);
            panels->addView(summary);
            summary->addView(cadran::kit::display("app/synopsis"_i18n, 23));
            const auto& synopsis = media && !media->overview.empty() ? media->overview : selected.overview;
            summary->addView(cadran::kit::label(synopsis.empty() ?
                (job.valid() ? "app/loading_synopsis"_i18n : "app/no_synopsis"_i18n) : synopsis, 20, "cadran/text2"));
            if (media && !media->cast.empty()) {
                auto* cast = cadran::kit::card(false, false);
                cast->setWidthPercentage(34);
                cast->setGap(8);
                panels->addView(cast);
                cast->addView(cadran::kit::display("app/cast"_i18n, 23));
                for (const auto& actor : media->cast)
                    cast->addView(cadran::kit::label(actor, 18, "cadran/text2"));
            }
            if (media)
                peoplePanel(list, *media, false);
        }
        if (!message.empty()) {
            list->addView(cadran::kit::label(message, 18, "cadran/text2"));
            if (!job.valid() && !media)
                button(list, "retry-details", "app/retry_details"_i18n, [this] { loadDetails(); });
        }
    }

    void mediaPanel(Box* list)
    {
        auto* columns = row(list);
        columns->setAlignItems(AlignItems::FLEX_START);
        const auto panel = [columns] {
            auto* card = cadran::kit::card(false, true);
            card->setPadding(14, 16, 16, 16);
            card->setGap(8);
            columns->addView(card);
            return card;
        };
        auto* specs = panel();
        specs->addView(cadran::kit::display("app/media_versions"_i18n, 23));
        const auto& version = media->versions[mediaVersion];
        if (media->versions.size() > 1) {
            std::vector<std::string> names;
            for (const auto& candidate : media->versions)
                names.push_back(candidate.name.empty() ? getStr("app/version_number", names.size() + 1) : candidate.name);
            choice(specs, "media-version", "app/media_version"_i18n, names, mediaVersion, [this](int index) {
                mediaVersion = index;
                detailsFocus = "media-version";
                dirty = true;
            });
        } else if (!version.name.empty() && version.name != selected.name) {
            auto* name = cadran::kit::label(version.name, 16, "cadran/text2");
            name->setSingleLine(true);
            specs->addView(name);
        }
        const auto metric = [this, specs](const std::string& key, const std::string& value) {
            auto* item = row(specs);
            item->setAlignItems(AlignItems::CENTER);
            item->setJustifyContent(JustifyContent::SPACE_BETWEEN);
            item->addView(cadran::kit::label(key, 17, "cadran/text2"));
            item->addView(cadran::kit::label(value.empty() ? "app/unavailable"_i18n : value, 18));
        };
        metric("app/video_codec"_i18n, version.videoCodec);
        metric("app/container"_i18n, version.container);
        metric("app/file_size"_i18n, version.size ? fileSize(version.size) : "");
        if (version.width > 0 && version.height > 0)
            metric("app/resolution"_i18n, std::to_string(version.width) + " × " + std::to_string(version.height));
        if (!version.videoRange.empty())
            metric("app/dynamic_range"_i18n, version.videoRange);
        trackList(panel(), "app/audio"_i18n, version.audio);
        trackList(panel(), "app/subtitles"_i18n, version.subtitles);
    }

    void choice(Box* parent, const std::string& id, const std::string& title,
                const std::vector<std::string>& options, int current, std::function<void(int)> select)
    {
        auto* view = cell(parent, id, title, options[current],
            [title, options, current, select = std::move(select)] {
                Application::pushActivity(new Activity(new Dropdown(title, options, select, current)));
            });
        view->setAccessibilityLabel(title);
        cadran::List::row(view, "list");
    }

    void savePreferences()
    {
        if (!preferences.save())
            message = "app/prefs_failed"_i18n;
        else if (message == "app/prefs_failed"_i18n)
            message.clear();
    }

    void trackChoice(Box* actions, const std::string& id, const std::string& title,
                     const std::vector<jellyfin::MediaTrack>& tracks, std::string& preference, bool subtitles)
    {
        std::vector<std::string> languages{""};
        std::vector<std::string> options{"app/server_default"_i18n};
        if (subtitles) {
            languages.push_back("off");
            options.push_back("app/off"_i18n);
        }
        for (const auto& track : tracks) {
            if (track.index >= 0 && !track.language.empty() && track.language != "und" && track.language.size() <= 64 &&
                std::find(languages.begin(), languages.end(), track.language) == languages.end()) {
                languages.push_back(track.language);
                options.push_back(track.language);
            }
        }
        if (!preference.empty() && std::find(languages.begin(), languages.end(), preference) == languages.end()) {
            languages.push_back(preference);
            options.push_back(getStr("app/language_unavailable", preference));
        }
        const int current = std::find(languages.begin(), languages.end(), preference) - languages.begin();
        const std::string heading = subtitles ? "app/preferred_subtitles"_i18n : "app/preferred_audio"_i18n;
        auto* view = iconButton(actions, id, title + " · " + (current == 0 ? "app/default"_i18n : options[current]),
            subtitles ? "\uE048" : "\uE050", [this, id, heading, &preference, options, current, languages] {
                auto* picker = new Dropdown(heading, options, [this, id, &preference, languages](int index) {
                    preference = languages[index];
                    detailsFocus = id;
                    savePreferences();
                    dirty = true;
                }, current);
                Application::pushActivity(new Activity(picker));
            });
        view->setMaxWidth(248);
        view->setAccessibilityLabel(heading);
        view->setAccessibilityValue(options[current]);
        if (options.size() == 1)
            view->setState(ButtonState::DISABLED);
    }

    std::string mediaTrackLabel(const jellyfin::MediaTrack& track)
    {
        const auto language = track.language.empty() || track.language == "und"
            ? "app/unknown_language"_i18n : track.language;
        auto description = track.title.empty() || track.title == track.language ? language : track.title + " · " + language;
        if (!track.codec.empty())
            description += " · " + track.codec;
        if (track.channels > 0)
            description += " · " + (track.channels == 6 ? "5.1" : track.channels == 8 ? "7.1" :
                getStr("app/audio_channels", track.channels));
        return description;
    }

    void trackList(Box* list, const std::string& title, const std::vector<jellyfin::MediaTrack>& tracks)
    {
        list->addView(cadran::kit::display(title, 23));
        if (tracks.empty())
            list->addView(cadran::kit::label("app/no_tracks"_i18n, 17, "cadran/text2"));
        for (const auto& track : tracks)
            list->addView(cadran::kit::label(mediaTrackLabel(track), 17, "cadran/text2"));
    }

    void settingsToggle(Box* card, const std::string& id, const std::string& title, bool& setting,
                        bool rebuild = false)
    {
        auto* view = new BooleanCell();
        view->setId(id);
        view->init(title, setting, [this, &setting, rebuild](bool value) {
            setting = value;
            const bool hadNotice = !message.empty();
            savePreferences();
            if (rebuild || hadNotice || !message.empty()) {
                preserveFocus();
                dirty = true;
            }
        });
        view->addGestureRecognizer(new TapGestureRecognizer(view));
        cadran::List::row(view);
        view->setActionsAvailable(!job.valid());
        card->addView(view);
    }

    void dashboardSettings(Box* card)
    {
        choice(card, "dashboard-style", "app/dashboard_style"_i18n,
               {"app/dashboard_classic"_i18n, "app/dashboard_cinematic"_i18n, "app/dashboard_spotlight"_i18n,
                "app/dashboard_poster_gallery"_i18n}, preferences.dashboardStyle, [this](int index) {
            preferences.dashboardStyle = index;
            settingsFocus = "dashboard-style";
            savePreferences();
            dirty = true;
        });
        choice(card, "dashboard-items", "app/dashboard_items"_i18n, {"3", "4", "5"}, preferences.shelfSize - 3, [this](int index) {
            preferences.shelfSize = index + 3;
            settingsFocus = "dashboard-items";
            savePreferences();
            loadDashboard();
            dirty = true;
        });
        const auto visibility = [this, card](const char* id, const std::string& title, int flag) {
            auto* view = new BooleanCell();
            view->setId(id);
            view->init(title, (preferences.dashboardSections & flag) != 0, [this, flag, id](bool visible) {
                if (visible)
                    preferences.dashboardSections |= flag;
                else
                    preferences.dashboardSections &= ~flag;
                settingsFocus = id;
                savePreferences();
                dirty = !message.empty();
            });
            view->addGestureRecognizer(new TapGestureRecognizer(view));
            cadran::List::row(view);
            card->addView(view);
        };
        visibility("show-carousel", "app/featured_movies"_i18n, 1);
        visibility("show-resume", "app/continue_watching"_i18n, 2);
        visibility("show-next-up", "app/next_up"_i18n, 4);
        visibility("show-latest", "app/dashboard_latest"_i18n, 8);
    }

    void downloadsSettings(Box* list)
    {
        try {
            const auto storage = jellyfin::downloadStorage();
            auto files = jellyfin::downloadedFiles();
            std::erase_if(selectedDownloads, [&](const auto& name) {
                return std::ranges::find(files, name, &jellyfin::DownloadFile::name) == files.end();
            });
            list->addView(cadran::kit::display(getStr("app/downloads_size", fileSize(storage.downloaded)), 23));
            if (storage.capacity) {
                auto* bar = new cadran::kit::Bar();
                const auto ratio = double(storage.downloaded) / double(storage.capacity);
                bar->set(static_cast<float>(std::clamp(ratio, 0.0, 1.0)));
                bar->setAccessibilityLabel(getStr("app/downloads_size", fileSize(storage.downloaded)));
                list->addView(bar);
                list->addView(cadran::kit::label(getStr("app/downloads_available", fileSize(storage.available),
                                                       fileSize(storage.capacity)), 17, "cadran/text2"));
            }
            if (files.empty()) {
                list->addView(cadran::kit::label("app/downloads_empty"_i18n, 18, "cadran/text2"));
                return;
            }
            auto* actions = row(list);
            auto* remove = button(actions, "delete-downloads", "app/downloads_delete"_i18n, [this] {
                const auto names = selectedDownloads;
                auto* dialog = new Dialog(getStr("app/downloads_confirm", names.size()));
                dialog->addButton("app/cancel"_i18n, [] {});
                dialog->addButton("app/delete"_i18n, [this, names] {
                    run(Operation::RemoveDownloads, "app/downloads_deleting"_i18n, [names](Reply&) {
                        for (const auto& name : names)
                            { jellyfin::deleteDownload(name); ClientState::eraseDownload(name); }
                    });
                });
                dialog->open();
            });
            if (selectedDownloads.empty() || job.valid())
                remove->setState(ButtonState::DISABLED);
            for (const auto& file : files) {
                button(list, "play-download-" + file.name, "app/play"_i18n + " - " + file.name,
                    [this, name = file.name] { playOffline(name); });
                auto* view = new BooleanCell();
                view->setId("download-file-" + file.name);
                view->init(file.name + " · " + fileSize(file.size), selectedDownloads.contains(file.name),
                    [this, name = file.name, remove](bool select) {
                        if (select)
                            selectedDownloads.insert(name);
                        else
                            selectedDownloads.erase(name);
                        remove->setState(selectedDownloads.empty() ? ButtonState::DISABLED : ButtonState::ENABLED);
                    });
                view->title->setSingleLine(true);
                view->addGestureRecognizer(new TapGestureRecognizer(view));
                cadran::List::row(view, "file");
                view->setActionsAvailable(!job.valid());
                list->addView(view);
            }
        } catch (const std::exception& error) {
            list->addView(cadran::kit::label(localizeError(error.what()), 18, "cadran/text2"));
        }
    }

    void playerLanguageSetting(Box* card, const char* id, bool subtitles)
    {
        auto& preference = subtitles ? preferences.subtitles : preferences.audio;
        std::vector<std::string> values{""};
        std::vector<std::string> labels{"app/server_default"_i18n};
        if (subtitles) {
            values.push_back("off");
            labels.push_back("app/off"_i18n);
        }
        for (const auto& [code, name] : mediaLanguages) {
            values.emplace_back(code);
            labels.emplace_back(name);
        }
        if (std::ranges::find(values, preference) == values.end()) {
            values.push_back(preference);
            labels.push_back(preference);
        }
        const auto current = std::ranges::find(values, preference) - values.begin();
        choice(card, id, subtitles ? "app/preferred_subtitles"_i18n : "app/preferred_audio"_i18n,
               labels, current, [this, id, &preference, values = std::move(values)](int index) {
            preference = values[index];
            settingsFocus = id;
            savePreferences();
            dirty = true;
        });
    }

    void playerSettings(Box* card)
    {
        const auto quality = std::ranges::find(Preferences::videoBitrates, preferences.videoBitrate) -
            Preferences::videoBitrates.begin();
        choice(card, "default-bitrate", "video/default_bitrate"_i18n, bitrateChoices(), quality, [this](int index) {
            preferences.videoBitrate = Preferences::videoBitrates[index];
            settingsFocus = "default-bitrate";
            savePreferences();
            dirty = true;
        });
        settingsToggle(card, "autoplay", "video/autoplay"_i18n, preferences.autoplay);
        choice(card, "episode-limit", "video/episode_limit"_i18n,
            {"app/off"_i18n, "1", "2", "3", "4", "5", "6", "7", "8", "9", "10"}, preferences.episodeLimit,
            [this](int value) { preferences.episodeLimit = value; savePreferences(); });
        settingsToggle(card, "phone-remote", "app/phone_remote"_i18n, preferences.remoteControl, true);
        if (preferences.remoteControl) {
            if (remote) {
                card->addView(cadran::kit::qr(remote->pairingUrl(), 210, "app/phone_remote_connect"_i18n,
                    remote->address(), 600));
                card->addView(cadran::kit::label(getStr("app/phone_remote_code", remote->pairingKey()),
                    16, "cadran/text2"));
                card->addView(cadran::kit::label("app/phone_remote_hint"_i18n, 16, "cadran/text2"));
            } else if (session.token.empty()) {
                card->addView(cadran::kit::label("app/phone_remote_sign_in"_i18n, 16, "cadran/text2"));
            } else {
                card->addView(cadran::kit::label(remoteFailed ? "app/phone_remote_failed"_i18n :
                    "app/phone_remote_starting"_i18n, 16, "cadran/text2"));
            }
        }
        playerLanguageSetting(card, "player-audio-language", false);
        playerLanguageSetting(card, "player-subtitle-language", true);
        card->addView(cadran::kit::label("app/player_language_hint"_i18n, 16, "cadran/text2"));
        constexpr std::array sizes{20, 30, 40, 48, 56, 64, 72, 80};
        const auto index = std::ranges::find(sizes, preferences.subtitleSize) - sizes.begin();
        choice(card, "subtitle-size", "app/subtitle_size"_i18n, {"20", "30", "40", "48", "56", "64", "72", "80"},
               index == int(sizes.size()) ? 1 : index, [this, sizes](int value) {
            preferences.subtitleSize = sizes[value];
            settingsFocus = "subtitle-size";
            savePreferences();
            dirty = true;
        });
        choice(card, "subtitle-background", "app/subtitle_background"_i18n, {"0%", "25%", "50%", "75%", "100%"},
               preferences.subtitleBackground / 25, [this](int value) {
            preferences.subtitleBackground = value * 25;
            settingsFocus = "subtitle-background";
            savePreferences();
            dirty = true;
        });
        auto* preview = new Box(Axis::COLUMN);
        preview->setAlignItems(AlignItems::CENTER);
        preview->setBackgroundLinearGradient(nvgRGB(26, 42, 69), nvgRGB(75, 97, 134), ViewBackground::HORIZONTAL_LINEAR);
        const auto sample = "app/subtitle_preview"_i18n;
        auto caption = std::make_unique<Image>();
        if (renderSubtitlePreview(*caption, sample, preferences.subtitleSize, preferences.subtitleBackground)) {
            caption->setAccessibilityLabel(sample);
            preview->addView(caption.release());
        } else {
            preview->setPadding(16);
            label(preview, sample, preferences.subtitleSize)->setTextColor(nvgRGB(255, 255, 255));
        }
        card->addView(preview);
    }

    void tickUpdateCheck()
    {
        if (autoUpdateJob.valid()) {
            if (autoUpdateJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            try {
                if (auto newer = autoUpdateJob.get(); newer && !availableUpdate && preferences.automaticUpdates) {
                    availableUpdate = std::move(newer);
                    if (screen == Screen::Home || (screen == Screen::Settings && settingsPage == SettingsPage::Updates)) {
                        preserveFocus();
                        dirty = true;
                    }
                }
            } catch (const std::exception&) {
                // A private release can be checked manually after supplying a token.
            }
        }
        if (!preferences.automaticUpdates || automaticUpdateStarted || !networkReady)
            return;
        automaticUpdateStarted = true;
        try {
            autoUpdateJob = std::async(std::launch::async, [token = githubToken] {
                return update::check(AppVersion, token);
            });
        } catch (const std::system_error&) {
            // The Settings action still allows a manual check.
        }
    }

    void updateSettings(Box* card)
    {
        settingsToggle(card, "automatic-updates", "app/automatic_updates"_i18n, preferences.automaticUpdates);
        card->addView(cadran::kit::label("app/update_private"_i18n, 18, "cadran/text2"));
        auto* actions = row(card);
        const auto check = [this] {
            settingsFocus = "update-check";
            run(Operation::CheckUpdate, "app/checking_update"_i18n, [token = githubToken](Reply& reply) {
                reply.release = update::check(AppVersion, token);
            });
        };
        button(actions, "update-check", "app/check_update"_i18n, check);
        button(actions, "update-token", "app/update_token"_i18n, [this, check] {
            Application::getPlatform()->getImeManager()->openForPassword([this, check](std::string token) {
                githubToken = std::move(token);
                if (!githubToken.empty())
                    check();
            }, "app/update_token"_i18n, "app/update_token_hint"_i18n, 256);
        });
        if (availableUpdate && !canInstallUpdate)
            card->addView(cadran::kit::label("app/update_path"_i18n, 18, "cadran/text2"));
        if (availableUpdate && canInstallUpdate) {
            button(card, "install-update", getStr("app/install_update", availableUpdate->version), [this] {
                auto* confirm = new Dialog("app/update_confirm"_i18n);
                confirm->addButton("app/cancel"_i18n, [] {});
                confirm->addButton("app/install"_i18n, [this] {
                    run(Operation::StageUpdate, "app/update_downloading"_i18n,
                        [release = *availableUpdate, token = githubToken](Reply& reply) {
                            update::stage(release, token);
                            reply.release = release;
                        });
                });
                confirm->open();
            });
        }
    }

    void tickScreensaver()
    {
        const Time now = getCPUTimeUsec();
        const Time input = Application::getLastInputTime();
        if (screen == Screen::Saver) {
            if (input != saverInput) {
                screen = Screen::Home;
                saverSince = now;
                dirty = true;
            } else if (now - saverFrame > 10'000'000) {
                ++saverIndex;
                saverFrame = now;
                dirty = true;
            }
        } else if (screen != Screen::Home) {
            saverSince = now;
        } else if (preferences.screenSaver && !job.valid() && dashboard &&
                   (!dashboard->movies.items.empty() || !dashboard->series.items.empty()) &&
                   now - std::max(input, saverSince) >= Time(preferences.screenSaver) * 60'000'000 &&
                   Application::getActivitiesStack().size() == 1) {
            preserveFocus();
            screen = Screen::Saver;
            saverInput = input;
            saverFrame = now;
            dirty = true;
        }
    }

    void saverScreen()
    {
        const auto& movies = dashboard->movies.items;
        const auto& series = dashboard->series.items;
        const size_t index = saverIndex % (movies.size() + series.size());
        const auto& item = index < movies.size() ? movies[index] : series[index - movies.size()];
        body->setAlignItems(AlignItems::CENTER);
        body->setJustifyContent(JustifyContent::CENTER);
        posters.addArtwork(body, item, 225, 326, "screensaver-poster");
        body->addView(cadran::kit::display(item.name, 28));
        body->addView(cadran::kit::label("app/screensaver_exit"_i18n, 16, "cadran/text2"));
    }

    void settingsScreen()
    {
        body->addView(cadran::kit::display("app/settings"_i18n, 34));
        auto* layout = row(body);
        layout->setGrow(1);
        layout->setShrink(1);
        layout->setGap(22);
        layout->setAlignItems(AlignItems::STRETCH);

        auto* rail = cadran::kit::card(false, false);
        rail->setId("settings-sidebar");
        rail->setAccessibilityLabel("app/settings"_i18n);
        rail->setWidth(240);
        rail->setShrink(0);
        rail->setPadding(10);
        rail->setGap(4);
        layout->addView(rail);
        std::string pageTitle;
        const auto category = [this, rail, &pageTitle](SettingsPage page, const char* id,
                                                       const std::string& title, const char* icon) {
            auto* entry = cell(rail, id, title, "", [this, page, id] {
                if (settingsPage != page) {
                    settingsPage = page;
                    settingsFocus = id;
                    message.clear();
                    dirty = true;
                }
            });
            cadran::List::row(entry, icon);
            entry->setHeight(46);
            if (settingsPage == page) {
                entry->setThemeColor("backgroundColor", "cadran/surf2");
                entry->setCornerRadius(10);
                entry->title->setThemeColor("textColor", "cadran/teal");
                pageTitle = title;
                preferred = entry;
            }
        };
        category(SettingsPage::Appearance, "settings-appearance", "app/settings_appearance"_i18n, "palette");
        category(SettingsPage::Dashboard, "settings-dashboard", "app/dashboard_settings"_i18n, "home");
        category(SettingsPage::Libraries, "settings-libraries", "app/libraries"_i18n, "folder");
        category(SettingsPage::Downloads, "settings-downloads", "app/downloads"_i18n, "folder");
        category(SettingsPage::Player, "settings-player", "app/settings_player"_i18n, "tv");
        category(SettingsPage::Account, "settings-account", "app/settings_account"_i18n, "user");
        category(SettingsPage::Updates, "settings-updates", "app/updates"_i18n, "server");

        auto* pane = new Box(Axis::COLUMN);
        pane->setWidth(0);
        pane->setGrow(1);
        pane->setGap(12);
        layout->addView(pane);
        pane->addView(cadran::kit::display(pageTitle, 26));
        auto* settings = scroll(pane, ScrollingBehavior::NATURAL);
        settings->getParent()->setAccessibilityLabel(pageTitle);
        settings->setPadding(2, 10, 10, 2);
        auto* card = cadran::kit::card(false, false);
        card->setPadding(16);
        card->setGap(6);
        settings->addView(card);

        switch (settingsPage) {
            case SettingsPage::Appearance: {
                const auto localeIndex = std::ranges::find(languageCodes, preferences.language) - languageCodes.begin();
                choice(card, "app-language", "app/app_language"_i18n,
                       {"app/system_language"_i18n, "English", "Español"}, localeIndex, [this](int index) {
                    preferences.language = languageCodes[index];
                    settingsFocus = "app-language";
                    message.clear();
                    applyLanguage();
                    savePreferences();
                    dirty = true;
                });
                choice(card, "theme", "app/theme"_i18n, {"app/theme_black"_i18n, "app/theme_white"_i18n,
                        "app/theme_amoled"_i18n, "app/theme_cinema"_i18n,
                        "app/theme_midnight"_i18n, "app/theme_plum"_i18n}, preferences.theme, [this](int index) {
                    preferences.theme = index;
                    settingsFocus = "theme";
                    applyTheme();
                    savePreferences();
                    dirty = true;
                });
                choice(card, "title-bar", "app/title_bar"_i18n,
                       {"app/title_bar_hidden"_i18n, "app/title_bar_compact"_i18n, "app/title_bar_full"_i18n},
                       preferences.titleBar, [this](int index) {
                    preferences.titleBar = index;
                    settingsFocus = "title-bar";
                    savePreferences();
                    dirty = true;
                });
                settingsToggle(card, "poster-colors", "app/poster_colors"_i18n, preferences.posterColors);
                choice(card, "background-style", "app/background_style"_i18n,
                       {"app/default"_i18n, "app/background_static"_i18n, "app/background_animated"_i18n},
                       preferences.backgroundStyle, [this](int index) {
                    preferences.backgroundStyle = index;
                    settingsFocus = "background-style";
                    savePreferences();
                    dirty = true;
                });
                constexpr std::array idle{0, 1, 5, 10};
                const int saver = std::ranges::find(idle, preferences.screenSaver) - idle.begin();
                choice(card, "screensaver", "app/screensaver"_i18n,
                       {"app/off"_i18n, getStr("app/minutes", 1), getStr("app/minutes", 5), getStr("app/minutes", 10)},
                       saver, [this, idle](int index) {
                    preferences.screenSaver = idle[index];
                    settingsFocus = "screensaver";
                    savePreferences();
                    dirty = true;
                });
                break;
            }
            case SettingsPage::Dashboard: dashboardSettings(card); break;
            case SettingsPage::Downloads: downloadsSettings(card); break;
            case SettingsPage::Player: playerSettings(card); break;
            case SettingsPage::Updates: updateSettings(card); break;
            case SettingsPage::Libraries: {
                auto* pageSize = cell(card, "page-size", "app/titles_per_page"_i18n, std::to_string(preferences.pageSize), [this] {
                    preferences.pageSize = preferences.pageSize == 30 ? 50 : preferences.pageSize == 50 ? 100 : 30;
                    settingsFocus = "page-size";
                    savePreferences();
                    dirty = true;
                });
                cadran::List::row(pageSize, "list");
                settingsToggle(card, "group-libraries", "app/group_libraries"_i18n, preferences.groupLibraries);
                break;
            }
            case SettingsPage::Account: {
                card->addView(cadran::kit::display(getStr("app/signed_in_as", username), 24));
                card->addView(cadran::kit::label(session.server, 18, "cadran/text2"));
                accountButtons(card);
                auto* actions = row(card);
                actions->setMarginTop(10);
                button(actions, "check", "app/check_connection"_i18n, [this] {
                    settingsFocus = "check";
                    checkConnection();
                });
                button(actions, "sign-out", "app/sign_out"_i18n, [this] {
                    auto* dialog = new Dialog("app/confirm_signout"_i18n);
                    dialog->addButton("app/cancel"_i18n, [] {});
                    dialog->addButton("app/sign_out"_i18n, [this] { signOut(); });
                    dialog->open();
                });
                break;
            }
        }
        if (!message.empty())
            label(settings, message);
        const auto focus = std::exchange(settingsFocus, {});
        if (!focus.empty())
            if (auto* restored = body->getView(focus))
                preferred = restored;
    }

    void aboutScreen()
    {
        body->addView(cadran::kit::display("app/about_title"_i18n, 34));
        auto* content = scroll(body, ScrollingBehavior::NATURAL);
        preferred = static_cast<ScrollingFrame*>(content->getParent());
        preferred->setAccessibilityLabel("app/about_title"_i18n);
        auto* card = cadran::kit::top_card(false);
        card->setGap(10);
        content->addView(card);
        card->addView(cadran::kit::kicker("info", "app/homebrew"_i18n));
        card->addView(cadran::kit::display(std::string("Jellyfin NX  v") + AppVersion, 24));
        card->addView(cadran::kit::label("app/about_description"_i18n, 18));
        if (dashboard && !dashboard->serverVersion.empty())
            card->addView(cadran::kit::label(getStr("app/connected_version", dashboard->serverVersion), 17, "cadran/text2"));

        auto* credits = cadran::kit::top_card(false);
        credits->setGap(8);
        content->addView(credits);
        credits->addView(cadran::kit::display("app/about_credits"_i18n, 22));
        for (const auto* key : {"app/credit_ui", "app/credit_playback", "app/credit_platform",
                                "app/credit_network", "app/credit_data", "app/credit_artwork",
                                "app/credit_license"})
            credits->addView(cadran::kit::label(getStr(key), 17, "cadran/text2"));
    }

    void render()
    {
        if (loggedScreen != screen) {
            diagnostics::log("screen", screenNames[static_cast<size_t>(screen)]);
            loggedScreen = screen;
        }
        dirty = false;
        if (screen == Screen::Video && video)
            return;
        preferred = nullptr;
        music = nullptr;
        if (video)
            video->stop();
        video = nullptr;
        downloadLabel = nullptr;
        railCaption = nullptr;
        const int titleBar = screen == Screen::Video ? 0 : preferences.titleBar;
        if (appliedTitleBar != titleBar) {
            frame->setHeaderStyle(HeaderStyle::REGULAR);
            if (titleBar == 1) {
                frame->getHeader()->setHeight(48);
                static_cast<Label*>(frame->getView("aurore/applet_frame/title_label"))->setFontSize(20);
            }
            frame->setHeaderVisibility(titleBar == 0 ? Visibility::GONE : Visibility::VISIBLE);
            appliedTitleBar = titleBar;
        }
        posters.resetViews();
        body->clearViews();
        body->setAlignItems(AlignItems::STRETCH);
        body->setJustifyContent(JustifyContent::FLEX_START);
        const bool fullscreen = screen == Screen::Video;
        frame->setFooterVisibility(fullscreen || AppletFrame::HIDE_BOTTOM_BAR ? Visibility::GONE : Visibility::VISIBLE);
        if (fullscreen)
            body->setPadding(0);
        else if (screen == Screen::Home)
            body->setPadding(16, 32, 16, 32);
        else
            body->setPadding(28, 48, 22, 48);
        switch (screen) {
            case Screen::Login: loginScreen(); break;
            case Screen::Home: homeScreen(); break;
            case Screen::Browse: browseScreen(); break;
            case Screen::Details: detailsScreen(); break;
            case Screen::Video:
                previewFrame.clear();
                video = new VideoPlayer(videoStream->url, videoStream->authorization, selected.name,
                                        preferences.audio, preferences.subtitles, videoOptions.startSeconds,
                                        videoDuration(),
                                        [this](VideoSetting setting) { videoSetting(setting); }, videoStartPaused,
                                        nextEpisode.has_value(), videoStream->directPlay,
                                        [this](double target) { seekVideo(target); });
                video->setSubtitleStyle(preferences.subtitleSize, preferences.subtitleBackground);
                try { video->setSubtitleDelay(ClientState::delay(subtitleSession(), selected.id)); } catch (const std::exception&) {}
                video->setGrow(1);
                body->addView(video);
                preferred = video->getDefaultFocus();
                break;
            case Screen::Music:
                if (themeTrack) music = new MusicPlayer(session, *themeTrack);
                else {
                    std::vector<jellyfin::Item> queue;
                    const auto& tracks = musicQueue.empty() ? itemPage.items : musicQueue;
                    for (const auto& item : tracks) if (item.type == "Audio") queue.push_back(item);
                    auto it = std::ranges::find_if(queue, [this](const auto& item) {
                        return selected.queuePosition >= 0 && item.queuePosition == selected.queuePosition && item.id == selected.id;
                    });
                    if (it == queue.end()) it = std::ranges::find(queue, selected.id, &jellyfin::Item::id);
                    if (it == queue.end()) music = new MusicPlayer(session, selected);
                    else {
                        const auto index = static_cast<std::size_t>(it - queue.begin());
                        music = new MusicPlayer(session, std::move(queue), index);
                    }
                }
                if (remoteMusicStart > 0) music->seekTo(std::exchange(remoteMusicStart, 0));
                music->setGrow(1);
                body->addView(music);
                preferred = music->getDefaultFocus();
                break;
            case Screen::Settings: settingsScreen(); break;
            case Screen::About: aboutScreen(); break;
            case Screen::Saver: saverScreen(); break;
        }
        if (!session.token.empty() && screen != Screen::Music && screen != Screen::Video && screen != Screen::Saver &&
            (downloadJob.valid() || !downloadNotice.empty())) {
            auto* status = row(body);
            status->setAlignItems(AlignItems::CENTER);
            downloadLabel = label(status, downloadJob.valid() ? "app/download_starting"_i18n : downloadNotice, 16);
            downloadLabel->setGrow(1);
            downloadLabel->setShrink(1);
            downloadLabel->setSingleLine(true);
            button(status, "download-action", downloadJob.valid() ? "app/download_cancel"_i18n : "app/dismiss"_i18n, [this] {
                if (downloadJob.valid()) {
                    downloadProgress->cancelled = true;
                } else {
                    downloadNotice.clear();
                    dirty = true;
                }
            });
        }
        frame->updateActionHint(BUTTON_B, "app/back"_i18n);
        frame->updateActionHint(BUTTON_LB, "app/previous_page"_i18n);
        frame->updateActionHint(BUTTON_RB, "app/next_page"_i18n);
        frame->updateActionHint(BUTTON_RT, "video/next_episode"_i18n);
        frame->updateActionHint(BUTTON_START, "hints/exit"_i18n);
        frame->updateActionHint(BUTTON_Y, sidebarAction());
        frame->setActionHidden(BUTTON_Y, screen != Screen::Home);
        frame->setActionAvailable(BUTTON_Y, screen == Screen::Home && !job.valid());
        frame->setActionAvailable(BUTTON_B, screen != Screen::Login && screen != Screen::Home &&
                                  (!job.valid() || (screen == Screen::Details && operation == Operation::Details)));
        frame->setActionAvailable(BUTTON_LB, canTurnPage(-1));
        frame->setActionAvailable(BUTTON_RB, canTurnPage(1));
        const bool canAdvance = screen == Screen::Details && nextEpisode && !job.valid();
        frame->setActionHidden(BUTTON_RT, !canAdvance);
        frame->setActionAvailable(BUTTON_RT, canAdvance);
        const auto stack = Application::getActivitiesStack();
        if (!stack.empty() && stack.back()->getContentView() == frame)
            Application::giveFocus(preferred ? preferred : body);
    }
};
} // namespace

#ifdef __SWITCH__
int main(int argc, char** argv)
#else
int main()
#endif
{
#ifdef __SWITCH__
    diagnostics::start("sdmc:/switch/jellyfin_nx");
#endif
    diagnostics::log("app", "startup");
    diagnostics::log("version", AppVersion);
    if (!Application::init()) {
        diagnostics::log("app", "ui_init_failed");
        return EXIT_FAILURE;
    }

    try { jellyfin::cleanPartialDownloads(); }
    catch (const std::exception&) { diagnostics::log("download", "partial_cleanup_failed"); }

    const auto curlStatus = curl_global_init(CURL_GLOBAL_DEFAULT);
    const bool networkReady = curlStatus == CURLE_OK;
    diagnostics::log("app", networkReady ? "network_ready" : "network_init_failed", curlStatus);
    Application::createWindow("Jellyfin NX");
    Application::setGlobalQuit(true);

#ifdef __SWITCH__
    std::string launchPath = argc > 0 && argv[0] ? argv[0] : "";
    if (launchPath.starts_with("/switch/"))
        launchPath.insert(0, "sdmc:");
    App app(networkReady, launchPath == update::InstallPath);
#else
    App app(networkReady);
#endif
    auto beforeUiDestruction = Application::getExitEvent()->subscribe([&app] { app.prepareExit(); });
    while (Application::mainLoop())
        app.tick();
    Application::getExitEvent()->unsubscribe(beforeUiDestruction);

    app.wait();
    jellyfin::releaseConnections();
    diagnostics::log("app", "shutdown");
#ifdef __SWITCH__
    if (const auto& staged = app.stagedUpdate(); staged && argc > 0) {
        romfsExit();
        try {
            update::installStaged(*staged, launchPath);
        } catch (const std::exception& error) {
            diagnostics::log("app", "update_install_failed");
            std::fprintf(stderr, "%s\n", error.what());
            curl_global_cleanup();
            return EXIT_FAILURE;
        }
    }
#endif
    if (networkReady)
        curl_global_cleanup();
    return EXIT_SUCCESS;
}
