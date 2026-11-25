// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace jellyfin {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
    long status = 0;
};

struct Session {
    std::string server;
    std::string deviceId;
    std::string userId;
    std::string token;
};

struct SavedLogin {
    Session session;
    std::string username;
};

struct Item {
    std::string id;
    std::string name;
    std::string type;
    std::string collection;
    std::string overview;
    std::string posterTag;
    std::string posterId;
    std::string seriesName;
    int year = 0;
    int progress = 0;
    bool folder = false;
    std::string thumbnailTag;
    std::string backdropTag;
    int unwatched = -1;
    int episodeNumber = -1;
    bool played = false;
    bool favorite = false;
};

struct Page {
    std::vector<Item> items;
    int total = 0;
};

struct MediaTrack {
    int index = -1;
    std::string title;
    std::string language;
    std::string codec;
    int channels = 0;
};

struct MediaVersion {
    std::string id;
    std::string name;
    std::string container;
    std::string videoCodec;
    std::uint64_t size = 0;
    std::vector<MediaTrack> audio;
    std::vector<MediaTrack> subtitles;
    int width = 0;
    int height = 0;
    std::string videoRange;
};

struct Person {
    std::string id;
    std::string name;
    std::string role;
    std::string type;
    std::string posterTag;
};

struct MediaDetails {
    std::string overview;
    std::string seriesName;
    std::optional<int> seasonNumber;
    std::optional<int> episodeNumber;
    std::optional<int> runtimeMinutes;
    std::vector<std::string> cast;
    std::vector<MediaVersion> versions;
    std::string originalTitle;
    std::string officialRating;
    int year = 0;
    std::optional<double> communityRating;
    std::string trailerUrl;
    std::string backdropTag;
    int unwatched = -1;
    std::vector<Person> people;
    bool played = false;
    bool favorite = false;
};

struct VideoSource {
    std::string url;
    std::string authorization;
};

struct Shelf {
    std::vector<Item> items;
    bool unavailable = false;
};

struct HomeFeed {
    std::string serverName;
    std::string serverVersion;
    std::string avatar;
    Shelf resume;
    Shelf nextUp;
    Shelf movies;
    Shelf series;
    Shelf favorites;
};

enum class Sort { Default, Name, Newest, Year, Rating };

std::string serverUrl(std::string address);
void checkServer(const std::string& server);
Session signIn(const std::string& server, const std::string& deviceId,
               const std::string& username, const std::string& password);
std::optional<SavedLogin> loadLogin();
void saveLogin(const Session& session, const std::string& username);
void forgetLogin();
Page libraries(const Session& session);
HomeFeed homeFeed(const Session& session, int shelfSize = 5);
Page children(const Session& session, const std::string& parent, int start, int limit,
              const std::string& search = {}, Sort sort = Sort::Default);
Page searchAll(const Session& session, int start, int limit, const std::string& search,
               Sort sort = Sort::Default);
MediaDetails mediaDetails(const Session& session, const Item& item,
                          const std::atomic<bool>* cancelled = nullptr);
VideoSource videoSource(const Session& session, const Item& item, const MediaVersion* version,
                        const std::string& audio, const std::string& subtitles);
void setPlayed(const Session& session, const Item& item, bool played);
void setFavorite(const Session& session, const Item& item, bool favorite);
std::optional<Item> themeSong(const Session& session, const Item& item);
std::string audioStream(const Session& session, const Item& item, const std::atomic<bool>& cancelled);
std::string lyrics(const Session& session, const Item& item, const std::atomic<bool>* cancelled = nullptr);
std::string poster(const Session& session, const std::string& itemId, const std::string& tag,
                   const std::atomic<bool>* cancelled = nullptr);
std::string backdrop(const Session& session, const std::string& itemId, const std::string& tag);
void signOut(const Session& session);

} // namespace jellyfin
