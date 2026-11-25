// SPDX-License-Identifier: GPL-3.0-or-later
#include "jellyfin.hpp"

#include <curl/curl.h>
#include <cassert>
#include <filesystem>
#include <fstream>

int main(int argc, char** argv)
{
    assert(argc == 4);
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    const std::string https = argv[1];
    const std::string http = argv[2];
    const std::string badHostname = argv[3];
    const std::filesystem::path loginFile = "sdmc:/switch/jellyfin_nx/session.json";
    assert(!jellyfin::loadLogin());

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
    const auto libraries = jellyfin::libraries(restored->session);
    assert(libraries.items.size() == 3);
    assert(libraries.items[0].collection == "movies");
    assert(libraries.items[1].collection == "tvshows");

    const auto home = jellyfin::homeFeed(session);
    assert(home.serverName == "Mock Cinema" && home.serverVersion == "10.11.0");
    assert(home.avatar.starts_with("\x89PNG"));
    assert(!home.resume.unavailable && home.resume.items.size() == 2);
    const auto& episode = home.resume.items[0];
    assert(episode.id == "episode-1" && episode.seriesName == "Example Show");
    assert(episode.posterId == "show-1" && episode.posterTag == "mock-cover" && episode.progress == 42);
    assert(home.resume.items[1].progress == 27);
    assert(jellyfin::poster(session, episode.posterId, episode.posterTag).starts_with("\x89PNG"));
    assert(!home.movies.unavailable && home.movies.items.size() == 2 && home.movies.items[0].id == "movie-01");
    assert(!home.series.unavailable && home.series.items.size() == 3);
    assert(home.series.items[0].id == "show-1" && home.series.items[0].type == "Series");
    assert(home.series.items[0].folder && home.series.items[0].posterTag == "mock-cover");
    assert(home.series.items[1].id == "show-2" && home.series.items[2].id == "show-3");
    assert(!home.favorites.unavailable && home.favorites.items.size() == 1 && home.favorites.items[0].id == "movie-05");

    auto incompleteSession = session;
    incompleteSession.deviceId = "test-failing-shelf";
    const auto incomplete = jellyfin::homeFeed(incompleteSession);
    assert(incomplete.avatar.empty());
    assert(incomplete.favorites.unavailable && incomplete.favorites.items.empty());
    assert(!incomplete.resume.unavailable && !incomplete.movies.unavailable && !incomplete.series.unavailable);
    assert(incomplete.series.items.size() == 2);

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

    const auto series = jellyfin::children(session, "shows", 0, 30);
    assert(series.items.size() == 1 && series.items[0].folder);
    const auto seasons = jellyfin::children(session, series.items[0].id, 0, 30);
    assert(seasons.items.size() == 1 && seasons.items[0].folder);
    const auto episodes = jellyfin::children(session, seasons.items[0].id, 0, 30);
    assert(episodes.items.size() == 1 && !episodes.items[0].folder);
    assert(jellyfin::children(session, "music", 0, 30).items.empty());
    expectError(0, [&] { jellyfin::children(session, "invalid&query", 0, 30); });

    jellyfin::forgetLogin();
    assert(!jellyfin::loadLogin() && !std::filesystem::exists(loginFile));
    jellyfin::signOut(restored->session);
    expectError(401, [&] { jellyfin::libraries(session); });
    std::ofstream(loginFile) << "{\"server\":\"http://example.invalid\"}";
    expectError(0, [] { jellyfin::loadLogin(); });
    jellyfin::saveLogin(session, "viewer");
    assert(jellyfin::loadLogin()->session.token == session.token);
    jellyfin::forgetLogin();
    curl_global_cleanup();
}
