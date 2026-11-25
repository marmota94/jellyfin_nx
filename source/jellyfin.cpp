// SPDX-License-Identifier: GPL-3.0-or-later
#include "jellyfin.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <string_view>
#include <unistd.h>

namespace jellyfin {
namespace {

using Json = nlohmann::json;
constexpr size_t MaxResponse = 4 * 1024 * 1024;
constexpr char LoginDirectory[] = "sdmc:/switch/jellyfin_nx";
constexpr char LoginPath[] = "sdmc:/switch/jellyfin_nx/session.json";
constexpr char TempLoginPath[] = "sdmc:/switch/jellyfin_nx/session.json.tmp";
constexpr size_t MaxSavedLogin = 4096;

struct Response {
    std::string body;
    size_t limit;
};

bool safeId(std::string_view id)
{
    return !id.empty() && id.size() <= 128 && std::ranges::all_of(id, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

size_t receive(char* data, size_t size, size_t count, void* context) noexcept
{
    auto& response = *static_cast<Response*>(context);
    if (size && count > (response.limit - response.body.size()) / size)
        return 0;
    const size_t bytes = size * count;
    try {
        response.body.append(data, bytes);
    } catch (...) {
        return 0;
    }
    return bytes;
}

std::string transfer(const Session& session, const std::string& target, const std::string* post,
                     const char* accept, size_t limit)
{
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        throw Error("Could not initialize the HTTP client.");

    curl_slist* rawHeaders = nullptr;
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    auto addHeader = [&](const std::string& header) {
        auto* next = curl_slist_append(rawHeaders, header.c_str());
        if (!next)
            throw Error("Could not prepare the request.");
        if (!rawHeaders)
            headers.reset(next);
        rawHeaders = next;
    };

    addHeader(accept);
    if (!session.deviceId.empty()) {
        std::string authorization = "Authorization: MediaBrowser Client=\"Jellyfin NX\", "
                                    "Device=\"Nintendo Switch\", DeviceId=\"" + session.deviceId +
                                    "\", Version=\"0.1.0\"";
        if (!session.token.empty())
            authorization += ", Token=\"" + session.token + "\"";
        addHeader(authorization);
    }
    if (post)
        addHeader("Content-Type: application/json");

    const std::string url = session.server + target;
    Response response{{}, limit};
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 8000L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl.get(), CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
#ifdef __SWITCH__
    // The console's trust store can lack Let's Encrypt's current roots.
    curl_easy_setopt(curl.get(), CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem");
#endif
    if (post) {
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, post->c_str());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(post->size()));
    }

    const auto result = curl_easy_perform(curl.get());
    if (result != CURLE_OK)
        throw Error(std::string("Connection failed: ") + curl_easy_strerror(result));

    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) {
        Error error("Jellyfin returned HTTP " + std::to_string(status) + ".");
        error.status = status;
        throw error;
    }

    return std::move(response.body);
}

Json request(const Session& session, const std::string& target, const std::string* post = nullptr,
             bool expectArray = false)
{
    auto document = Json::parse(transfer(session, target, post, "Accept: application/json", MaxResponse),
                                nullptr, false);
    if (expectArray ? !document.is_array() : !document.is_object())
        throw Error("The server did not return valid Jellyfin JSON.");
    return document;
}

std::string getText(const Json& object, const char* key)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_string() ? field->get<std::string>() : std::string{};
}

int getNumber(const Json& object, const char* key)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_number_integer() &&
           *field >= 0 && *field <= 1000000000 ? field->get<int>() : 0;
}

double getTicks(const Json& object, const char* key)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_number_integer() && *field >= 0
        ? field->get<double>() : 0;
}

std::vector<Item> readItems(const Json& entries, bool groupSeries = false)
{
    std::vector<Item> items;
    for (const auto& entry : entries) {
        if (!entry.is_object())
            continue;
        Item item;
        item.id = getText(entry, "Id");
        item.name = getText(entry, "Name");
        if (!safeId(item.id) || item.name.empty())
            continue;
        item.type = getText(entry, "Type");
        item.collection = getText(entry, "CollectionType");
        item.overview = getText(entry, "Overview");
        item.seriesName = getText(entry, "SeriesName");
        item.posterId = item.id;
        item.year = getNumber(entry, "ProductionYear");
        const auto images = entry.find("ImageTags");
        if (images != entry.end() && images->is_object())
            item.posterTag = getText(*images, "Primary");
        const auto userData = entry.find("UserData");
        if (userData != entry.end() && userData->is_object()) {
            const auto percentage = userData->find("PlayedPercentage");
            const auto duration = getTicks(entry, "RunTimeTicks");
            const double progress = percentage != userData->end() && percentage->is_number()
                ? percentage->get<double>()
                : duration > 0 ? 100 * getTicks(*userData, "PlaybackPositionTicks") / duration : 0;
            item.progress = static_cast<int>(std::clamp(progress, 0.0, 100.0));
        }
        if (item.type == "Episode") {
            const auto seriesId = getText(entry, "SeriesId");
            const auto seriesPoster = getText(entry, "SeriesPrimaryImageTag");
            if (safeId(seriesId) && safeId(seriesPoster)) {
                item.posterId = seriesId;
                item.posterTag = seriesPoster;
            }
            // Recent TV includes existing shows that just received new episodes.
            if (groupSeries) {
                if (!safeId(seriesId) || item.seriesName.empty())
                    continue;
                item.id = seriesId;
                item.name = item.seriesName;
                item.seriesName.clear();
                item.type = "Series";
                item.overview.clear();
                item.year = 0;
                item.progress = 0;
                item.posterId = seriesId;
                item.posterTag = seriesPoster;
            }
        }
        const auto folder = entry.find("IsFolder");
        item.folder = (folder != entry.end() && folder->is_boolean() && folder->get<bool>()) ||
                      item.type == "Series" || item.type == "Season" || item.type == "MusicAlbum" ||
                      item.type == "MusicArtist" || item.type == "BoxSet" || item.type == "Playlist";
        if (!groupSeries || !std::ranges::any_of(items, [&](const Item& existing) { return existing.id == item.id; }))
            items.push_back(std::move(item));
    }
    return items;
}

Page readPage(const Json& document)
{
    const auto entries = document.find("Items");
    if (entries == document.end() || !entries->is_array())
        throw Error("The server did not return a Jellyfin library list.");
    return {readItems(*entries), getNumber(document, "TotalRecordCount")};
}

} // namespace

std::string serverUrl(std::string address)
{
    const auto begin = address.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        throw Error("Enter your Jellyfin server address.");
    address = address.substr(begin, address.find_last_not_of(" \t\r\n") - begin + 1);
    if (address.find("://") == std::string::npos)
        address.insert(0, "https://");

    const size_t scheme = address.starts_with("https://") ? 8 : address.starts_with("http://") ? 7 : 0;
    if (!scheme || address.size() <= scheme || address.size() > 1024 || address[scheme] == '/' ||
        address.find_first_of("@?#\\") != std::string::npos ||
        std::ranges::any_of(address, [](unsigned char c) { return c <= ' ' || c == 127; }))
        throw Error("Enter a valid server address, without credentials or a query.");

    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
    if (!url || curl_url_set(url.get(), CURLUPART_URL, address.c_str(), 0) != CURLUE_OK)
        throw Error("Enter a valid Jellyfin server address.");

    while (address.back() == '/')
        address.pop_back();
    return address;
}

void checkServer(const std::string& server)
{
    Session connection;
    connection.server = serverUrl(server);
    const auto info = request(connection, "/System/Info/Public");
    if (getText(info, "ProductName").find("Jellyfin") == std::string::npos &&
        (getText(info, "Version").empty() || getText(info, "Id").empty()))
        throw Error("This address did not respond as a Jellyfin server.");
}

Session signIn(const std::string& server, const std::string& deviceId,
               const std::string& username, const std::string& password)
{
    Session session;
    session.server = serverUrl(server);
    if (!session.server.starts_with("https://"))
        throw Error("Sign-in requires an HTTPS server URL.");
    if (username.empty() || !safeId(deviceId))
        throw Error("Enter a username before signing in.");

    session.deviceId = deviceId;
    const auto payload = Json{{"Username", username}, {"Pw", password}}.dump();
    const auto response = request(session, "/Users/AuthenticateByName", &payload);
    const auto user = response.find("User");
    if (user != response.end() && user->is_object())
        session.userId = getText(*user, "Id");
    session.token = getText(response, "AccessToken");
    if (!safeId(session.userId) || !safeId(session.token))
        throw Error("Jellyfin returned an invalid sign-in response.");
    return session;
}

std::optional<SavedLogin> loadLogin()
{
    FILE* file = std::fopen(LoginPath, "rb");
    if (!file && errno == ENOENT)
        return std::nullopt;
    if (!file)
        throw Error("Could not read the saved login from the SD card.");

    std::array<char, MaxSavedLogin + 1> data;
    const size_t size = std::fread(data.data(), 1, data.size(), file);
    const bool readFailed = std::ferror(file);
    std::fclose(file);
    if (readFailed)
        throw Error("Could not read the saved login from the SD card.");
    const auto json = size <= MaxSavedLogin ? Json::parse(data.data(), data.data() + size, nullptr, false) : Json();
    if (!json.is_object())
        throw Error("The saved login is invalid. Sign in again.");

    SavedLogin login{
        {getText(json, "server"), getText(json, "deviceId"), getText(json, "userId"), getText(json, "token")},
        getText(json, "username")
    };
    try {
        login.session.server = serverUrl(std::move(login.session.server));
    } catch (const Error&) {
        throw Error("The saved login is invalid. Sign in again.");
    }
    if (!login.session.server.starts_with("https://") || !safeId(login.session.deviceId) ||
        !safeId(login.session.userId) || !safeId(login.session.token) ||
        login.username.empty() || login.username.size() > 512)
        throw Error("The saved login is invalid. Sign in again.");
    return login;
}

void saveLogin(const Session& session, const std::string& username)
{
    const auto data = Json{{"server", session.server}, {"deviceId", session.deviceId},
                           {"userId", session.userId}, {"token", session.token}, {"username", username}}.dump();
    if (data.size() > MaxSavedLogin)
        throw Error("The login is too large to save.");

    std::error_code error;
    std::filesystem::create_directories(LoginDirectory, error);
    if (error || (::unlink(TempLoginPath) != 0 && errno != ENOENT))
        throw Error("Could not prepare the saved login on the SD card.");
    const int fd = ::open(TempLoginPath, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        throw Error("Could not write the saved login to the SD card.");

    size_t sent = 0;
    while (sent < data.size()) {
        const auto written = ::write(fd, data.data() + sent, data.size() - sent);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            break;
        sent += static_cast<size_t>(written);
    }
    const bool written = sent == data.size() && ::fsync(fd) == 0;
    const bool closed = ::close(fd) == 0;
    // libnx cannot rename over an existing file. An existing login is no longer usable here.
    if (!written || !closed || (::unlink(LoginPath) != 0 && errno != ENOENT) ||
        std::rename(TempLoginPath, LoginPath) != 0) {
        ::unlink(TempLoginPath);
        throw Error("Could not save the login to the SD card.");
    }
}

void forgetLogin()
{
    const bool removed = ::unlink(LoginPath) == 0 || errno == ENOENT;
    const bool removedTemp = ::unlink(TempLoginPath) == 0 || errno == ENOENT;
    if (!removed || !removedTemp)
        throw Error("Could not remove the saved login from the SD card.");
}

Page libraries(const Session& session)
{
    return readPage(request(session, "/UserViews?UserId=" + session.userId));
}

HomeFeed homeFeed(const Session& session)
{
    HomeFeed feed;
    constexpr size_t shelfSize = 5;
    const auto common = "UserId=" + session.userId +
        "&Fields=Overview&EnableImages=true&EnableImageTypes=Primary";
    auto load = [&](Shelf& shelf, auto fetch) {
        try {
            shelf.items = fetch();
            if (shelf.items.size() > shelfSize)
                shelf.items.resize(shelfSize);
        } catch (const Error& error) {
            if (error.status == 401)
                throw;
            shelf.unavailable = true;
        }
    };

    load(feed.resume, [&] {
        return readPage(request(session, "/UserItems/Resume?" + common +
            "&Limit=5&MediaTypes=Video&EnableUserData=true&EnableTotalRecordCount=false")).items;
    });
    load(feed.movies, [&] {
        return readItems(request(session, "/Items/Latest?" + common +
            "&Limit=5&IncludeItemTypes=Movie&GroupItems=false", nullptr, true));
    });
    load(feed.series, [&] {
        auto series = readItems(request(session, "/Items/Latest?" + common +
            "&Limit=20&IncludeItemTypes=Series,Episode&GroupItems=false", nullptr, true), true);
        if (series.size() < shelfSize) {
            // Many recently added episodes may all belong to the same series.
            try {
                auto recentlyAdded = readItems(request(session, "/Items/Latest?" + common +
                    "&Limit=5&IncludeItemTypes=Series&GroupItems=false", nullptr, true));
                for (auto& item : recentlyAdded) {
                    if (series.size() == shelfSize)
                        break;
                    if (!std::ranges::any_of(series, [&](const Item& recent) { return recent.id == item.id; }))
                        series.push_back(std::move(item));
                }
            } catch (const Error& error) {
                if (error.status == 401)
                    throw;
            }
        }
        return series;
    });
    load(feed.favorites, [&] {
        return readPage(request(session, "/Items?" + common +
            "&Limit=5&IsFavorite=true&Recursive=true&IncludeItemTypes=Movie,Series,Episode"
            "&EnableTotalRecordCount=false")).items;
    });

    try {
        Session connection;
        connection.server = session.server;
        const auto info = request(connection, "/System/Info/Public");
        feed.serverName = getText(info, "ServerName");
        feed.serverVersion = getText(info, "Version");
    } catch (const Error&) {
        // The dashboard can still show the saved server address.
    }
    if (safeId(session.userId) && session.userId != "." && session.userId != "..") {
        try {
            feed.avatar = transfer(session, "/Users/" + session.userId +
                "/Images/Primary?maxWidth=96&maxHeight=96&quality=85&format=Jpg",
                nullptr, "Accept: image/jpeg, image/png", 64 * 1024);
        } catch (const Error&) {
            // Jellyfin returns 404 for accounts without an avatar.
        }
    }
    return feed;
}

Page children(const Session& session, const std::string& parent, int start, int limit,
              const std::string& search)
{
    if (!safeId(parent))
        throw Error("Jellyfin returned an invalid library ID.");
    std::string target = "/Items?UserId=" + session.userId + "&ParentId=" + parent +
        "&StartIndex=" + std::to_string(start) + "&Limit=" + std::to_string(limit) +
        "&Fields=Overview&EnableTotalRecordCount=true&EnableImages=true&EnableImageTypes=Primary";
    if (search.empty()) {
        target += "&SortBy=IndexNumber,SortName&SortOrder=Ascending";
    } else {
        if (search.size() > 512)
            throw Error("The search query is too long.");
        std::unique_ptr<char, decltype(&curl_free)> encoded(
            curl_easy_escape(nullptr, search.data(), static_cast<int>(search.size())), curl_free);
        if (!encoded)
            throw Error("Could not encode the search query.");
        target += "&Recursive=true&SearchTerm=";
        target += encoded.get();
    }
    return readPage(request(session, target));
}

std::string poster(const Session& session, const std::string& itemId, const std::string& tag)
{
    if (!safeId(itemId) || !safeId(tag) || itemId == "." || itemId == "..")
        return {};
    return transfer(session, "/Items/" + itemId + "/Images/Primary?tag=" + tag +
        "&maxWidth=240&maxHeight=360&quality=82&format=Jpg",
        nullptr, "Accept: image/jpeg, image/png", 256 * 1024);
}

void signOut(const Session& session)
{
    const std::string body;
    transfer(session, "/Sessions/Logout", &body, "Accept: application/json", MaxResponse);
}

} // namespace jellyfin
