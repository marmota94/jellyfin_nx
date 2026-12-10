// SPDX-License-Identifier: GPL-3.0-or-later
#include "download.hpp"
#include "diagnostics.hpp"
#include "jellyfin.hpp"
#include "preferences.hpp"

#include <curl/curl.h>
#include <cassert>
#include <filesystem>
#include <fstream>

int main(int argc, char** argv)
{
    assert(argc == 4);
    diagnostics::start("logs");
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    const std::string https = argv[1];
    const std::string http = argv[2];
    const std::string badHostname = argv[3];
    const std::filesystem::path loginFile = "sdmc:/switch/jellyfin_nx/session.json";
    const auto loginBackup = loginFile.string() + ".bak";
    assert(!jellyfin::loadLogin());

    auto preferences = Preferences::load();
    assert(preferences.theme == 0 && !preferences.posterColors && !preferences.groupLibraries);
    assert(!preferences.sidebarCollapsed && preferences.titleBar == 0);
    assert(preferences.language == "auto");
    assert(preferences.videoBitrate == jellyfin::VideoBitrateOriginal);
    preferences.theme = 3;
    preferences.titleBar = 1;
    preferences.posterColors = preferences.groupLibraries = true;
    preferences.audio = "spa";
    preferences.subtitles = "off";
    preferences.videoBitrate = 5'000'000;
    preferences.language = "es-419";
    preferences.sidebarCollapsed = true;
    preferences.dashboardStyle = 1;
    preferences.dashboardSections = 5;
    preferences.shelfSize = 4;
    preferences.screenSaver = 5;
    preferences.automaticUpdates = true;
    preferences.subtitleSize = 80;
    assert(preferences.save());
    preferences.pageSize = 50;
    assert(preferences.save());
    preferences = Preferences::load();
    assert(preferences.theme == 3 && preferences.posterColors && preferences.groupLibraries);
    assert(preferences.pageSize == 50 && preferences.audio == "spa" && preferences.subtitles == "off");
    assert(preferences.videoBitrate == 5'000'000);
    assert(preferences.language == "es-419");
    assert(preferences.sidebarCollapsed && preferences.titleBar == 1);
    assert(preferences.dashboardStyle == 1 && preferences.dashboardSections == 5 && preferences.shelfSize == 4);
    assert(preferences.screenSaver == 5 && preferences.automaticUpdates);
    assert(preferences.subtitleSize == 80);
    std::filesystem::copy_file(Preferences::Path, Preferences::Backup);
    std::ofstream(Preferences::Path) << "{";
    const auto recoveredPreferences = Preferences::load();
    assert(recoveredPreferences.pageSize == 50 && recoveredPreferences.language == "es-419");
    assert(preferences.save());

    jellyfin::checkServer(https + "/");
    jellyfin::checkServer(http);

    const auto expectError = [](long status, const auto& action) {
        try {
            action();
            assert(false);
        } catch (const jellyfin::Error& error) {
            assert(error.status == status);
        }
    };
    assert(jellyfin::serverUrl("  jellyfin.example.com:8920/jellyfin///  ") ==
           "https://jellyfin.example.com:8920/jellyfin");
    assert(jellyfin::serverUrl("http://[::1]:8096/") == "http://[::1]:8096");
    expectError(0, [] { jellyfin::serverUrl("  "); });
    expectError(0, [] { jellyfin::serverUrl("https://user:pass@jellyfin.example.com"); });
    expectError(0, [] { jellyfin::serverUrl("jellyfin.example.com?token=secret"); });
    expectError(0, [] { jellyfin::serverUrl("https://jellyfin.example.com:99999"); });
    expectError(0, [] { jellyfin::serverUrl("ftp://jellyfin.example.com"); });
    expectError(0, [&] { jellyfin::checkServer(badHostname); });
    expectError(0, [&] { jellyfin::signIn(http, "device", "viewer", "some-password"); });
    expectError(401, [&] { jellyfin::signIn(https, "device", "viewer", "wrong"); });

    const auto session = jellyfin::signIn(https, "device", "viewer", "p\"ass");
    jellyfin::saveLogin(session, "viewer");
    assert(std::filesystem::is_regular_file(loginFile));
    std::ifstream saved(loginFile);
    const std::string json((std::istreambuf_iterator<char>(saved)), {});
    assert(json.find("\"Pw\"") == std::string::npos && json.find("password") == std::string::npos);
    assert(json.find("p\\\"ass") == std::string::npos);
    saved.close();
    const auto restored = jellyfin::loadLogin();
    assert(restored && restored->username == "viewer");
    assert(restored->session.server == session.server && restored->session.deviceId == session.deviceId);
    std::filesystem::rename(loginFile, loginBackup);
    assert(jellyfin::loadLogin()->session.token == session.token);
    jellyfin::saveLogin(session, "viewer");
    assert(!std::filesystem::exists(loginBackup));
    const auto libraries = jellyfin::libraries(restored->session);
    assert(libraries.items.size() == 3);
    assert(libraries.items[0].collection == "movies");
    assert(libraries.items[1].collection == "tvshows");

    const auto home = jellyfin::homeFeed(session);
    assert(home.serverName == "Mock Cinema" && home.serverVersion == "10.11.0");
    assert(home.avatar.starts_with("\x89PNG"));
    assert(home.avatar.size() > 64 * 1024);
    assert(!home.resume.unavailable && home.resume.items.size() == 2);
    const auto& episode = home.resume.items[0];
    assert(episode.id == "episode-1" && episode.seriesName == "Example Show");
    assert(episode.posterId == "show-1" && episode.posterTag == "mock-cover" && episode.progress == 42);
    assert(episode.seriesId == "show-1" && episode.seasonNumber == 1);
    const auto nextEpisode = jellyfin::nextEpisode(session, episode);
    assert(nextEpisode && nextEpisode->id == "episode-2" && nextEpisode->seasonNumber == 2 && nextEpisode->episodeNumber == 1);
    assert(!jellyfin::nextEpisode(session, *nextEpisode));
    assert(!jellyfin::nextEpisode(session, home.resume.items[1]));
    assert(home.resume.items[1].progress == 27);
    assert(home.resume.items[1].playbackPositionSeconds == 0.00027);
    assert(!home.nextUp.unavailable && home.nextUp.items.size() == 1 &&
           home.nextUp.items[0].episodeNumber == 3);
    assert(jellyfin::poster(session, episode.posterId, episode.posterTag).starts_with("\x89PNG"));
    assert(!home.movies.unavailable && home.movies.items.size() == 2 && home.movies.items[0].id == "movie-01");
    assert(home.movies.items[0].backdropTag == "mock-backdrop");
    assert(jellyfin::backdrop(session, home.movies.items[0].id, home.movies.items[0].backdropTag).starts_with("\x89PNG"));
    assert(jellyfin::backdrop(session, "..", "mock-backdrop").empty());
    assert(!home.series.unavailable && home.series.items.size() == 3);
    assert(home.series.items[0].id == "show-1" && home.series.items[0].type == "Series");
    assert(home.series.items[0].folder && home.series.items[0].posterTag == "mock-cover");
    assert(home.series.items[1].id == "show-2" && home.series.items[2].id == "show-3");
    assert(!home.favorites.unavailable && home.favorites.items.size() == 1 && home.favorites.items[0].id == "movie-05");

    auto incompleteSession = session;
    incompleteSession.deviceId = "test-legacy-avatar";
    assert(jellyfin::homeFeed(incompleteSession).avatar.starts_with("\x89PNG"));
    incompleteSession.deviceId = "test-failing-shelf";
    const auto incomplete = jellyfin::homeFeed(incompleteSession);
    assert(incomplete.avatar.empty());
    assert(incomplete.favorites.unavailable && incomplete.favorites.items.empty());
    assert(!incomplete.resume.unavailable && !incomplete.movies.unavailable && !incomplete.series.unavailable);
    assert(incomplete.series.items.size() == 2);
    incompleteSession.deviceId = "carousel-empty-fixture";
    const auto empty = jellyfin::homeFeed(incompleteSession, 3);
    assert(!empty.movies.unavailable && empty.movies.items.empty());
    assert(!empty.nextUp.unavailable && !empty.nextUp.items.empty());

    const auto movies = jellyfin::children(session, "movies", 0, 30);
    assert(movies.items.size() == 30 && movies.total == 31);
    assert(movies.items[0].name == "Movie 01" && movies.items[0].overview == "A film description.");
    assert(movies.items[0].posterTag == "mock-cover" && movies.items[1].posterTag.empty());
    assert(jellyfin::poster(session, movies.items[0].id, movies.items[0].posterTag).starts_with("\x89PNG"));
    assert(jellyfin::poster(session, "..", "mock-cover").empty());
    expectError(404, [&] { jellyfin::poster(session, "movie-04", "mock-cover"); });
    const auto next = jellyfin::children(session, "movies", 30, 30);
    assert(next.items.size() == 1 && next.items[0].id == "movie-31");
    const auto results = jellyfin::children(session, "movies", 0, 30, "café & 100%");
    assert(results.total == 1 && results.items.at(0).id == "movie-01");
    assert(jellyfin::children(session, "movies", 0, 30, "no matching title").items.empty());
    const auto sorted = jellyfin::children(session, "movies", 0, 1, {}, jellyfin::Sort::Rating);
    assert(sorted.total == 31 && sorted.items.at(0).id == "movie-31");
    const auto globalResults = jellyfin::searchAll(session, 0, 30, "Example", jellyfin::Sort::Name);
    assert(globalResults.total == 1 && globalResults.items.at(0).id == "show-1");
    assert(jellyfin::searchAll(session, 0, 30, {}).items.empty());

    const auto details = jellyfin::mediaDetails(session, movies.items[0]);
    assert(details.overview == "A more complete synopsis.");
    assert(details.runtimeMinutes == 126 && !details.seasonNumber && !details.episodeNumber);
    assert(details.originalTitle == "Original Movie" && details.officialRating == "PG-13" &&
           details.communityRating == 8.4 && details.year == 2024);
    assert(details.trailerUrl == "https://trailers.example.test/watch?movie=01");
    assert(!jellyfin::mediaDetails(session, next.items[0]).runtimeMinutes);
    assert((details.cast == std::vector<std::string>{"Greta James as Pilot", "Gita Singh"}));
    assert(details.people.size() == 3 && details.people.back().type == "Director");
    assert(jellyfin::poster(session, details.people[0].id, details.people[0].posterTag).starts_with("\x89PNG"));
    assert(details.versions.size() == 2);
    const auto& primary = details.versions[0];
    assert(primary.id == "version-4k" && primary.name == "4K" && primary.container == "mkv");
    assert(primary.videoCodec == "hevc" && primary.size == 12345678901ULL);
    assert(primary.width == 3840 && primary.height == 2160 && primary.videoRange == "HDR10");
    assert(primary.audio.size() == 2 && primary.subtitles.size() == 1);
    assert(primary.audio[0].index == 0 && primary.audio[0].title == "English 5.1");
    assert(primary.audio[0].language == "eng" && primary.audio[0].codec == "dts");
    assert(primary.audio[0].channels == 6);
    assert(primary.audio[1].language == "spa" && primary.audio[1].title == "Latin American Spanish");
    assert(primary.subtitles[0].index == 3 && primary.subtitles[0].language == "spa");
    const auto preferredLanguages = jellyfin::videoSource(session, movies.items[0], &primary, "en-US", "es-419");
    assert(preferredLanguages.url.find("&AudioStreamIndex=0") != std::string::npos);
    assert(preferredLanguages.url.find("&AllowAudioStreamCopy=false") != std::string::npos);
    assert(preferredLanguages.url.find("&SubtitleStreamIndex=3") != std::string::npos);
    const auto& secondary = details.versions[1];
    assert(secondary.videoCodec == "h264" && secondary.subtitles.at(0).index == 0);
    const auto resumed = jellyfin::videoSource(session, movies.items[0], &secondary, "spa", "off",
        {.audioIndex = 1, .subtitleIndex = 0, .videoBitrate = 1'000'000, .startSeconds = 12.25});
    assert(resumed.url.find("MediaSourceId=version-hd") != std::string::npos);
    assert(resumed.url.find("VideoBitRate=1000000") != std::string::npos);
    assert(resumed.url.find("StartTimeTicks=122500000") != std::string::npos);
    assert(resumed.url.find("AudioStreamIndex=1") != std::string::npos);
    assert(resumed.url.find("SubtitleMethod=Encode&SubtitleStreamIndex=0") != std::string::npos);
    assert(resumed.url.find("&AllowAudioStreamCopy=true") != std::string::npos);
    assert(resumed.url.find("&AllowVideoStreamCopy=false") != std::string::npos);
    assert(jellyfin::preferredTextSubtitle(secondary, "en-US") == 0);
    assert(!jellyfin::preferredTextSubtitle(secondary, "off"));
    assert(jellyfin::textSubtitle(session, movies.items[0], secondary, 0).find("00:00:17,250") != std::string::npos);
    expectError(0, [&] { jellyfin::textSubtitle(session, movies.items[0], secondary, 99); });
    auto imageSubtitles = secondary;
    imageSubtitles.subtitles[0].codec = "hdmv_pgs_subtitle";
    assert(!jellyfin::preferredTextSubtitle(imageSubtitles, "eng"));
    expectError(0, [&] { jellyfin::textSubtitle(session, movies.items[0], imageSubtitles, 0); });
    const auto separate = jellyfin::videoSource(session, movies.items[0], &secondary, "eng", "off",
        {.audioIndex = 1, .subtitleIndex = 0, .startSeconds = 12.25, .separateSubtitle = true});
    assert(separate.subtitleIndex == 0 && separate.audioIndex == 1);
    assert(separate.url.find("SubtitleMethod") == std::string::npos &&
           separate.url.ends_with("SubtitleStreamIndex=-1"));
    const auto unburnedImage = jellyfin::videoSource(session, movies.items[0], &imageSubtitles, "eng", "eng",
        {.clientSubtitlesOnly = true});
    assert(unburnedImage.subtitleIndex == -1 && unburnedImage.url.ends_with("SubtitleStreamIndex=-1"));
    assert(unburnedImage.url.find("SubtitleMethod") == std::string::npos &&
           unburnedImage.url.find("AllowVideoStreamCopy=true") != std::string::npos);
    const auto unburnedOnFailure = jellyfin::videoSource(session, movies.items[0], &secondary, "eng", "eng",
        {.clientSubtitlesOnly = true});
    assert(unburnedOnFailure.subtitleIndex == -1 && unburnedOnFailure.url.ends_with("SubtitleStreamIndex=-1"));
    assert(unburnedOnFailure.url.find("SubtitleMethod") == std::string::npos);
    const auto autoVideo = jellyfin::videoSource(session, movies.items[0], &secondary, {}, "off",
        {.videoBitrate = jellyfin::VideoBitrateAuto});
    assert(autoVideo.url.find("MaxWidth=1280&MaxHeight=720") != std::string::npos);
    assert(autoVideo.url.find("&VideoBitRate=") == std::string::npos);
    assert(autoVideo.url.find("&AllowVideoStreamCopy=true") != std::string::npos);
    const auto original = jellyfin::videoSource(session, movies.items[0], &secondary, {}, "off",
        {.videoBitrate = jellyfin::VideoBitrateOriginal});
    assert(original.url.find("&AllowAudioStreamCopy=true&AllowVideoStreamCopy=true") != std::string::npos);
    assert(original.url.find("&VideoBitRate=") == std::string::npos);
    assert(original.url.find("&MaxWidth=") == std::string::npos);
    const jellyfin::VideoOptions directOptions{.videoBitrate = jellyfin::VideoBitrateOriginal, .startSeconds = 12.25};
    const auto direct = jellyfin::negotiateVideoSource(session, movies.items[0], &secondary, "eng", "off", directOptions);
    assert(direct.directPlay && direct.playSessionId == "fixture-play-session" && direct.mediaSourceId == "version-hd");
    assert(direct.url == session.server + "/Videos/movie-01/stream.mp4?Static=true&MediaSourceId=version-hd&PlaySessionId=fixture-play-session");
    assert(direct.audioIndex == 1 && direct.subtitleIndex == -1 && direct.defaultSubtitleIndex == 0);
    auto localDirectOptions = directOptions;
    localDirectOptions.subtitleIndex = 0;
    localDirectOptions.separateSubtitle = true;
    const auto localDirect = jellyfin::negotiateVideoSource(session, movies.items[0], &secondary, "eng", {}, localDirectOptions);
    assert(localDirect.directPlay && localDirect.subtitleIndex == 0);
    auto clientImageOptions = directOptions;
    clientImageOptions.clientSubtitlesOnly = true;
    const auto clientImage = jellyfin::negotiateVideoSource(session, movies.items[0], &imageSubtitles,
                                                            "eng", "eng", clientImageOptions);
    assert(clientImage.directPlay && clientImage.subtitleIndex == 0);
    jellyfin::reportVideoPlayback(session, movies.items[0], direct, jellyfin::PlaybackEvent::Start, 12.25, false, directOptions);
    jellyfin::reportVideoPlayback(session, movies.items[0], direct, jellyfin::PlaybackEvent::Progress, 20, true, directOptions);
    jellyfin::reportVideoPlayback(session, movies.items[0], direct, jellyfin::PlaybackEvent::Stop, 30, false, directOptions);
    const auto resumedDetails = jellyfin::mediaDetails(session, movies.items[0]);
    assert(resumedDetails.playbackPositionSeconds == 30);
    auto remoteItem = movies.items[0];
    remoteItem.id = "movie-02";
    const auto fallback = jellyfin::negotiateVideoSource(session, remoteItem, &secondary, "eng", "off", directOptions);
    assert(!fallback.directPlay && fallback.playSessionId != "remote-id" && fallback.url.starts_with(session.server));
    assert(fallback.url.find("StartTimeTicks=122500000") != std::string::npos);
    auto mkvVersion = secondary;
    mkvVersion.container = "mkv";
    auto mkvItem = movies.items[0];
    mkvItem.id = "movie-03";
    const auto mkv = jellyfin::negotiateVideoSource(session, mkvItem, &mkvVersion, "eng", "off", directOptions);
    assert(mkv.directPlay && mkv.url.starts_with(session.server + "/Videos/movie-03/stream.mkv?Static=true"));
    const auto refreshed = jellyfin::videoSource(session, movies.items[0], &secondary, {}, "off",
        {.videoBitrate = jellyfin::VideoBitrateOriginal});
    assert(original.url != refreshed.url && original.url.find("&PlaySessionId=") != std::string::npos);
    auto withBitrate = secondary;
    withBitrate.videoBitrate = 3'500'000;
    const auto originalSeek = jellyfin::videoSource(session, movies.items[0], &withBitrate, {}, "off",
        {.videoBitrate = jellyfin::VideoBitrateOriginal, .startSeconds = 5});
    assert(originalSeek.url.find("&AllowVideoStreamCopy=false") != std::string::npos);
    assert(originalSeek.url.find("&VideoBitRate=3500000") != std::string::npos);
    assert(originalSeek.url.find("&MaxWidth=") == std::string::npos);
    const auto automaticAudio = jellyfin::videoSource(session, movies.items[0], &primary, "eng", "spa",
        {.audioIndex = -1, .subtitleIndex = -1});
    assert(automaticAudio.url.find("AudioStreamIndex=") == std::string::npos);
    assert(automaticAudio.url.ends_with("SubtitleStreamIndex=-1"));
    expectError(0, [&] { jellyfin::videoSource(session, movies.items[0], &primary, {}, {}, {.audioIndex = 99}); });
    auto invalidItem = movies.items[0];
    invalidItem.id = "..";
    expectError(0, [&] { jellyfin::mediaDetails(session, invalidItem); });
    expectError(0, [&] { jellyfin::setPlayed(session, invalidItem, true); });

    const auto series = jellyfin::children(session, "shows", 0, 30);
    assert(series.items.size() == 1 && series.items[0].folder);
    const auto& show = series.items[0];
    assert(show.unwatched == 3 && !show.played && !show.favorite);
    const auto showDetails = jellyfin::mediaDetails(session, show);
    assert(!showDetails.played && !showDetails.favorite && showDetails.people.size() == 1);
    assert(jellyfin::themeSong(session, show)->id == "audio-1");
    assert(!jellyfin::themeSong(session, movies.items[0]));
    jellyfin::setPlayed(session, show, true);
    jellyfin::setFavorite(session, show, true);
    const auto updatedShow = jellyfin::children(session, "shows", 0, 30).items.at(0);
    assert(updatedShow.played && updatedShow.favorite && updatedShow.unwatched == 0);
    jellyfin::setPlayed(session, show, false);
    jellyfin::setFavorite(session, show, false);
    const auto resetShow = jellyfin::mediaDetails(session, show);
    assert(!resetShow.played && !resetShow.favorite);
    const auto seasons = jellyfin::children(session, series.items[0].id, 0, 30);
    assert(seasons.items.size() == 1 && seasons.items[0].folder && seasons.items[0].unwatched == 1);
    const auto episodes = jellyfin::children(session, seasons.items[0].id, 0, 30);
    assert(episodes.items.size() == 1 && !episodes.items[0].folder);
    assert(episodes.items[0].episodeNumber == 3 && !episodes.items[0].played &&
           episodes.items[0].thumbnailTag == "mock-cover");
    assert(episodes.items[0].seriesId.empty());
    const auto nextFromSeason = jellyfin::nextEpisode(session, episodes.items[0]);
    assert(nextFromSeason && nextFromSeason->id == "episode-2");
    auto episodeWithOverview = episodes.items[0];
    episodeWithOverview.overview = "Synopsis from the library.";
    const auto episodeDetails = jellyfin::mediaDetails(session, episodeWithOverview);
    assert(episodeDetails.overview == "Synopsis from the library.");
    assert(episodeDetails.seriesName == "Example Show" && episodeDetails.runtimeMinutes == 43);
    assert(episodeDetails.runtimeSeconds == 2580.25);
    assert(episodeDetails.seasonNumber == 1 && episodeDetails.episodeNumber == 3);
    assert(episodeDetails.versions.size() == 1 && episodeDetails.versions[0].videoCodec == "h264");
    assert(episodeDetails.versions[0].audio.size() == 1 && episodeDetails.versions[0].audio[0].index == -1);
    const auto playback = jellyfin::videoSource(session, episodeWithOverview, &episodeDetails.versions[0], "eng", "spa");
    assert(playback.url.starts_with(https + "/Videos/episode-1/stream.mp4?"));
    assert(playback.url.find("MaxWidth=1280&MaxHeight=720") != std::string::npos);
    assert(playback.url.find("SubtitleMethod=Encode&SubtitleStreamIndex=2") != std::string::npos);
    assert(playback.url.find("AudioStreamIndex=") == std::string::npos);
    assert(playback.url.find(session.token) == std::string::npos);
    assert(playback.authorization.find("Token=\"" + session.token + "\"") != std::string::npos);
    assert(jellyfin::videoSource(session, episodeWithOverview, nullptr, {}, "off").url.ends_with("SubtitleStreamIndex=-1"));
    expectError(0, [&] { jellyfin::videoSource(session, invalidItem, nullptr, {}, {}); });
    std::atomic<bool> cancelDetails{true};
    expectError(0, [&] { jellyfin::mediaDetails(session, episodeWithOverview, &cancelDetails); });
    auto retryConnection = session;
    retryConnection.deviceId = "detail-retry-fixture";
    expectError(503, [&] { jellyfin::mediaDetails(retryConnection, episodeWithOverview); });
    assert(jellyfin::mediaDetails(retryConnection, episodeWithOverview).episodeNumber == 3);
    const auto music = jellyfin::children(session, "music", 0, 30);
    assert(music.items.size() == 1 && music.items[0].posterId == "album-1" && music.items[0].posterTag == "mock-cover");
    const auto& track = music.items[0];
    assert(track.runtimeSeconds == 121.5);
    assert(jellyfin::poster(session, track.posterId, track.posterTag).starts_with("\x89PNG"));
    std::atomic<bool> cancelAudio{false};
    assert(jellyfin::audioStream(session, track, cancelAudio) == "fixture-audio-data");
    auto directTrack = track;
    directTrack.id = "audio-direct";
    assert(jellyfin::audioStream(session, directTrack, cancelAudio) == "fixture-direct-audio");
    assert(jellyfin::lyrics(session, track, &cancelAudio).find("Along the river") != std::string::npos);
    auto withoutLyrics = track;
    withoutLyrics.id = "no-lyrics";
    assert(jellyfin::lyrics(session, withoutLyrics).empty());
    cancelAudio = true;
    expectError(0, [&] { jellyfin::audioStream(session, track, cancelAudio); });
    expectError(0, [&] { jellyfin::lyrics(session, track, &cancelAudio); });
    expectError(0, [&] { jellyfin::children(session, "invalid&query", 0, 30); });

    jellyfin::DownloadProgress interrupted;
    interrupted.cancelled = true;
    expectError(0, [&] { jellyfin::download(session, movies.items[0], interrupted); });
    const std::filesystem::path downloadDirectory = loginFile.parent_path() / "downloads";
    assert(!std::filesystem::exists(downloadDirectory));
    std::filesystem::create_directory(downloadDirectory);
    const auto legacyPartial = [&](int index) {
        return downloadDirectory / (".download-" + std::to_string(index) + ".part");
    };
    for (int index = 0; index < 128; ++index)
        std::ofstream(legacyPartial(index)) << "interrupted";
    jellyfin::DownloadProgress downloadProgress;
    const auto downloaded = jellyfin::download(session, movies.items[0], downloadProgress);
    for (int index = 0; index < 128; ++index) {
        std::ifstream partial(legacyPartial(index));
        std::string contents;
        partial >> contents;
        assert(contents == "interrupted");
        partial.close();
        assert(std::filesystem::remove(legacyPartial(index)));
    }
    const std::string expectedMedia = "fixture-video-data";
    assert(std::filesystem::path(downloaded) == downloadDirectory / "Movie 01 [movie-01].mp4");
    assert(downloadProgress.received == expectedMedia.size() && downloadProgress.total == expectedMedia.size());
    jellyfin::DownloadProgress duplicate;
    expectError(0, [&] { jellyfin::download(session, movies.items[0], duplicate); });
    std::ifstream media(downloaded, std::ios::binary);
    const std::string mediaBytes((std::istreambuf_iterator<char>(media)), {});
    assert(mediaBytes == expectedMedia);
    media.close();

    jellyfin::DownloadProgress lowerProgress;
    const auto lower = jellyfin::download(session, movies.items[0], lowerProgress, jellyfin::DownloadQuality::HD720);
    assert(std::filesystem::path(lower) == downloadDirectory / "Movie 01 [movie-01] [720p].mp4");
    assert(lowerProgress.received == std::string("fixture-720p-video").size());
    jellyfin::DownloadProgress fullProgress;
    const auto full = jellyfin::download(session, movies.items[0], fullProgress, jellyfin::DownloadQuality::HD1080);
    assert(std::filesystem::path(full) == downloadDirectory / "Movie 01 [movie-01] [1080p].mp4");
    assert(fullProgress.received == std::string("fixture-1080p-video").size());
    auto blocked = movies.items[0];
    blocked.id = "blocked-movie";
    jellyfin::DownloadProgress blockedProgress;
    expectError(403, [&] { jellyfin::download(session, blocked, blockedProgress, jellyfin::DownloadQuality::HD720); });

    const auto partial = downloadDirectory / ".download-123.part";
    const auto currentPartial = downloadDirectory / ".download-aB3dE0.part";
    const auto partialDirectory = downloadDirectory / ".download-aB3dE1.part";
    const auto partialSymlink = downloadDirectory / ".download-aB3dE2.part";
    const auto foreignPartial = downloadDirectory / "notes.part";
    const auto foreign = downloadDirectory / "notes.mp4";
    std::ofstream(partial) << "incomplete";
    std::ofstream(currentPartial) << "incomplete";
    std::filesystem::create_directory(partialDirectory);
    std::filesystem::create_symlink(foreign.filename(), partialSymlink);
    std::ofstream(foreignPartial) << "unrelated partial";
    std::ofstream(foreign) << "not a Jellyfin download";
    const auto files = jellyfin::downloadedFiles();
    const auto storage = jellyfin::downloadStorage();
    assert(files.size() == 3 && storage.downloaded == expectedMedia.size() + lowerProgress.received + fullProgress.received);
    assert(storage.capacity > 0 && storage.available <= storage.capacity);
    jellyfin::cleanPartialDownloads();
    assert(!std::filesystem::exists(partial) && !std::filesystem::exists(currentPartial));
    assert(std::filesystem::is_directory(partialDirectory) && std::filesystem::is_symlink(partialSymlink));
    assert(std::filesystem::exists(foreignPartial) && std::filesystem::exists(foreign));
    assert(jellyfin::downloadStorage().downloaded == storage.downloaded);
    expectError(0, [&] { jellyfin::deleteDownload("../session.json"); });
    expectError(0, [&] { jellyfin::deleteDownload(foreign.filename().string()); });
    for (const auto& file : files) {
        jellyfin::deleteDownload(file.name);
        jellyfin::deleteDownload(file.name);
    }
    assert(jellyfin::downloadedFiles().empty() && jellyfin::downloadStorage().downloaded == 0);
    for (const auto& path : {partialDirectory, partialSymlink, foreignPartial, foreign})
        assert(std::filesystem::remove(path));
    assert(std::filesystem::is_empty(downloadDirectory));

    std::filesystem::rename(loginFile, loginBackup);
    jellyfin::forgetLogin();
    assert(!jellyfin::loadLogin() && !std::filesystem::exists(loginFile) && !std::filesystem::exists(loginBackup));
    jellyfin::signOut(restored->session);
    expectError(401, [&] { jellyfin::libraries(session); });
    std::ofstream(loginFile) << "{\"server\":\"http://example.invalid\"}";
    expectError(0, [] { jellyfin::loadLogin(); });
    jellyfin::saveLogin(session, "viewer");
    assert(jellyfin::loadLogin()->session.token == session.token);
    jellyfin::forgetLogin();
    jellyfin::releaseConnections();
    curl_global_cleanup();
}
