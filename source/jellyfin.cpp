// SPDX-License-Identifier: GPL-3.0-or-later
#include "jellyfin.hpp"
#include "diagnostics.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace jellyfin {
namespace {

using Json = nlohmann::json;
constexpr size_t MaxResponse = 4 * 1024 * 1024;
constexpr char LoginDirectory[] = "sdmc:/switch/jellyfin_nx";
constexpr char LoginPath[] = "sdmc:/switch/jellyfin_nx/session.json";
constexpr char TempLoginPath[] = "sdmc:/switch/jellyfin_nx/session.json.tmp";
constexpr char BackupLoginPath[] = "sdmc:/switch/jellyfin_nx/session.json.bak";
constexpr size_t MaxSavedLogin = 4096;
constexpr std::int64_t TicksPerSecond = 10'000'000;

struct Response {
    std::string body;
    size_t limit;
    bool tooLarge = false;
};

bool safeId(std::string_view id)
{
    return !id.empty() && id.size() <= 128 && std::ranges::all_of(id, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

bool safeItemId(std::string_view id)
{
    return safeId(id) && id != "." && id != "..";
}

std::string languageFamily(std::string_view language)
{
    std::string code(language.substr(0, language.find_first_of("-_")));
    std::ranges::transform(code, code.begin(), [](unsigned char ch) { return std::tolower(ch); });
    constexpr std::array aliases{
        std::pair{"en", "eng"}, std::pair{"es", "spa"}, std::pair{"pt", "por"}, std::pair{"fr", "fra"},
        std::pair{"fre", "fra"}, std::pair{"de", "deu"}, std::pair{"ger", "deu"}, std::pair{"it", "ita"},
        std::pair{"ja", "jpn"}, std::pair{"ko", "kor"}, std::pair{"zh", "zho"}, std::pair{"chi", "zho"},
        std::pair{"nl", "nld"}, std::pair{"dut", "nld"}, std::pair{"pl", "pol"}, std::pair{"ru", "rus"},
        std::pair{"ar", "ara"}, std::pair{"hi", "hin"}, std::pair{"tr", "tur"},
    };
    for (const auto& [alias, standard] : aliases)
        if (code == alias)
            return standard;
    return code;
}

const MediaTrack* preferredTrack(const std::vector<MediaTrack>& tracks, std::string_view language)
{
    if (language.empty())
        return nullptr;
    const auto exact = std::ranges::find_if(tracks, [language](const MediaTrack& track) {
        return track.index >= 0 && track.language == language;
    });
    if (exact != tracks.end())
        return &*exact;
    const auto family = languageFamily(language);
    const auto similar = std::ranges::find_if(tracks, [&family](const MediaTrack& track) {
        return track.index >= 0 && languageFamily(track.language) == family;
    });
    return similar != tracks.end() ? &*similar : nullptr;
}

std::string authorizationFor(const Session& session)
{
    std::string header = "MediaBrowser Client=\"Jellyfin NX\", Device=\"Nintendo Switch\", DeviceId=\"" +
                         session.deviceId + "\", Version=\"0.1.0\"";
    if (!session.token.empty())
        header += ", Token=\"" + session.token + "\"";
    return header;
}

int checkCancellation(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept
{
    return static_cast<const std::atomic<bool>*>(context)->load(std::memory_order_relaxed);
}

size_t receive(char* data, size_t size, size_t count, void* context) noexcept
{
    auto& response = *static_cast<Response*>(context);
    if (size && count > (response.limit - response.body.size()) / size) {
        response.tooLarge = true;
        return 0;
    }
    const size_t bytes = size * count;
    try {
        response.body.append(data, bytes);
    } catch (...) {
        return 0;
    }
    return bytes;
}

// DNS and TLS session caches can be shared across request threads with locking.
class SharedCaches {
public:
    SharedCaches()
    {
        share = curl_share_init();
        if (!share)
            return;
        curl_share_setopt(share, CURLSHOPT_LOCKFUNC, lock);
        curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, unlock);
        curl_share_setopt(share, CURLSHOPT_USERDATA, this);
        curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    }

    ~SharedCaches()
    {
        if (share)
            curl_share_cleanup(share);
    }

    SharedCaches(const SharedCaches&) = delete;
    SharedCaches& operator=(const SharedCaches&) = delete;

    CURLSH* get() const { return share; }

private:
    static void lock(CURL*, curl_lock_data data, curl_lock_access, void* context) noexcept
    {
        static_cast<SharedCaches*>(context)->mutexes[index(data)].lock();
    }

    static void unlock(CURL*, curl_lock_data data, void* context) noexcept
    {
        static_cast<SharedCaches*>(context)->mutexes[index(data)].unlock();
    }

    static size_t index(curl_lock_data data)
    {
        return static_cast<size_t>(data) < LockCount ? static_cast<size_t>(data) : 0;
    }

    static constexpr size_t LockCount = CURL_LOCK_DATA_LAST;
    CURLSH* share = nullptr;
    std::array<std::mutex, LockCount> mutexes;
};

SharedCaches*& cacheSlot()
{
    // Released explicitly before curl_global_cleanup, not by a static destructor.
    static auto* caches = new SharedCaches();
    return caches;
}

CURLSH* sharedCaches()
{
    auto* caches = cacheSlot();
    return caches ? caches->get() : nullptr;
}

std::string transfer(const Session& session, const std::string& target, const std::string* post,
                     const char* accept, size_t limit, const std::atomic<bool>* cancelled = nullptr,
                     long timeoutMs = 8000, const char* method = nullptr)
{
    if (cancelled && cancelled->load(std::memory_order_relaxed))
        throw Error("The request was cancelled.");

    const std::string_view mediaType = accept;
    const bool artwork = mediaType.starts_with("Accept: image/");
    const bool lyrics = target.starts_with("/Audio/") && target.ends_with("/Lyrics");
    const char* component = artwork ? "jellyfin.artwork" : lyrics ? "jellyfin.lyrics" :
        mediaType.starts_with("Accept: audio/") ? "jellyfin.audio" : "jellyfin";
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) {
        diagnostics::log(component, "curl_init_failed");
        throw Error("Could not initialize the HTTP client.");
    }

    curl_slist* rawHeaders = nullptr;
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    auto addHeader = [&](const std::string& header) {
        auto* next = curl_slist_append(rawHeaders, header.c_str());
        if (!next) {
            diagnostics::log(component, "header_allocation_failed");
            throw Error("Could not prepare the request.");
        }
        if (!rawHeaders)
            headers.reset(next);
        rawHeaders = next;
    };

    addHeader(accept);
    if (!session.deviceId.empty())
        addHeader("Authorization: " + authorizationFor(session));
    if (post)
        addHeader("Content-Type: application/json");

    const std::string url = session.server + target;
    Response response{{}, limit};
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, timeoutMs);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl.get(), CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    if (auto* share = sharedCaches())
        curl_easy_setopt(curl.get(), CURLOPT_SHARE, share);
    if (cancelled) {
        curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, checkCancellation);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, cancelled);
    }
#ifdef __SWITCH__
    // The console's trust store can lack Let's Encrypt's current roots.
    curl_easy_setopt(curl.get(), CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem");
#endif
    if (post) {
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, post->c_str());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(post->size()));
    }
    if (method)
        curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, method);

    const auto result = curl_easy_perform(curl.get());
    if (result == CURLE_ABORTED_BY_CALLBACK)
        throw Error("The request was cancelled.");
    if (response.tooLarge) {
        diagnostics::log(component, "response_too_large");
        throw Error("The server response is too large for the app.");
    }
    if (result != CURLE_OK) {
        diagnostics::log(component, "curl_failed", static_cast<long>(result));
        throw Error(std::string("Connection failed: ") + curl_easy_strerror(result));
    }

    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) {
        if (status != 404 || (!artwork && !lyrics))
            diagnostics::log(component, "http_failed", status);
        Error error("Jellyfin returned HTTP " + std::to_string(status) + ".");
        error.status = status;
        throw error;
    }

    return std::move(response.body);
}

Json request(const Session& session, const std::string& target, const std::string* post = nullptr,
             bool expectArray = false, const std::atomic<bool>* cancelled = nullptr)
{
    auto document = Json::parse(transfer(session, target, post, "Accept: application/json", MaxResponse, cancelled),
                                nullptr, false);
    if (expectArray ? !document.is_array() : !document.is_object()) {
        diagnostics::log("jellyfin", "invalid_json_response");
        throw Error("The server did not return valid Jellyfin JSON.");
    }
    return document;
}

std::string getText(const Json& object, const char* key)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_string() ? field->get<std::string>() : std::string{};
}

std::optional<std::uint64_t> getUnsigned(const Json& object, const char* key)
{
    const auto field = object.find(key);
    if (field == object.end() || !field->is_number_integer())
        return std::nullopt;
    if (field->is_number_unsigned())
        return field->get<std::uint64_t>();
    const auto value = field->get<std::int64_t>();
    if (value < 0)
        return std::nullopt;
    return static_cast<std::uint64_t>(value);
}

std::optional<int> getIndex(const Json& object, const char* key)
{
    if (const auto index = getUnsigned(object, key); index && *index <= std::numeric_limits<int>::max())
        return static_cast<int>(*index);
    return std::nullopt;
}

bool getFlag(const Json& object, const char* key, bool fallback = false)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_boolean() ? field->get<bool>() : fallback;
}

std::string httpsTrailer(const Json& value)
{
    auto url = getText(value, "Url");
    if (!url.starts_with("https://") || url.size() > 2048 ||
        std::ranges::any_of(url, [](unsigned char c) { return c <= ' ' || c == 127 || c == '\\'; }))
        return {};
    const auto authority = std::string_view(url).substr(8, url.find_first_of("/?#", 8) - 8);
    if (authority.empty() || authority.find('@') != authority.npos)
        return {};
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    return parsed && curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0) == CURLUE_OK ? url : "";
}

MediaVersion readMediaVersion(const Json& source, const std::string& fallbackName)
{
    MediaVersion version;
    version.id = getText(source, "Id");
    version.name = getText(source, "Name");
    if (version.name.empty())
        version.name = fallbackName;
    version.container = getText(source, "Container");
    version.size = getUnsigned(source, "Size").value_or(0);

    const auto streams = source.find("MediaStreams");
    if (streams == source.end() || !streams->is_array())
        return version;
    for (const auto& stream : *streams) {
        if (!stream.is_object())
            continue;
        const auto type = getText(stream, "Type");
        if (type == "Video") {
            if (version.videoCodec.empty()) {
                version.videoCodec = getText(stream, "Codec");
                version.width = getIndex(stream, "Width").value_or(0);
                version.height = getIndex(stream, "Height").value_or(0);
                version.videoBitrate = getIndex(stream, "BitRate").value_or(0);
                version.videoRange = getText(stream, "VideoRangeType");
                if (version.videoRange.empty() || version.videoRange == "Unknown")
                    version.videoRange = getText(stream, "VideoRange");
            }
            continue;
        }
        if (type != "Audio" && type != "Subtitle")
            continue;

        MediaTrack track;
        track.index = getIndex(stream, "Index").value_or(-1);
        track.title = getText(stream, "DisplayTitle");
        if (track.title.empty())
            track.title = getText(stream, "Title");
        track.language = getText(stream, "Language");
        track.codec = getText(stream, "Codec");
        if (type == "Audio") {
            track.channels = getIndex(stream, "Channels").value_or(0);
            track.sampleRate = getIndex(stream, "SampleRate").value_or(0);
        }
        (type == "Audio" ? version.audio : version.subtitles).push_back(std::move(track));
    }
    return version;
}

int getNumber(const Json& object, const char* key)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_number_integer() &&
           *field >= 0 && *field <= 1000000000 ? field->get<int>() : 0;
}

bool validTrickplay(const Trickplay& value)
{
    // Bounds apply to the decoded sprite sheet as well as its compressed body.
    return safeId(value.mediaSourceId) && value.width > 0 && value.width <= 320 &&
        value.height > 0 && value.height <= 180 && value.tileWidth > 0 && value.tileWidth <= 20 &&
        value.tileHeight > 0 && value.tileHeight <= 20 && value.width * value.tileWidth <= 4096 &&
        value.height * value.tileHeight <= 4096 && value.thumbnailCount > 0 &&
        value.thumbnailCount <= 1'000'000 && value.intervalMs > 0 && value.intervalMs <= 600'000;
}

double getTicks(const Json& object, const char* key)
{
    const auto field = object.find(key);
    return field != object.end() && field->is_number_integer() && *field >= 0
        ? field->get<double>() : 0;
}

std::string readBackdropTag(const Json& entry)
{
    if (const auto backdrops = entry.find("BackdropImageTags");
        backdrops != entry.end() && backdrops->is_array() && !backdrops->empty() && (*backdrops)[0].is_string()) {
        auto tag = (*backdrops)[0].get<std::string>();
        if (safeId(tag))
            return tag;
    }
    return {};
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
        if (!safeItemId(item.id) || item.name.empty())
            continue;
        item.type = getText(entry, "Type");
        item.collection = getText(entry, "CollectionType");
        item.overview = getText(entry, "Overview");
        item.seriesName = getText(entry, "SeriesName");
        item.posterId = item.id;
        item.year = getNumber(entry, "ProductionYear");
        const auto duration = getTicks(entry, "RunTimeTicks");
        item.runtimeSeconds = duration / TicksPerSecond;
        if (item.type == "Episode") {
            item.episodeNumber = getIndex(entry, "IndexNumber").value_or(-1);
            item.seasonNumber = getIndex(entry, "ParentIndexNumber").value_or(-1);
            const auto seriesId = getText(entry, "SeriesId");
            if (safeItemId(seriesId))
                item.seriesId = seriesId;
        }
        const auto images = entry.find("ImageTags");
        if (images != entry.end() && images->is_object())
            item.posterTag = getText(*images, "Primary");
        if (item.type == "Episode")
            item.thumbnailTag = item.posterTag;
        item.backdropTag = readBackdropTag(entry);
        if (item.type == "Audio" && item.posterTag.empty()) {
            const auto albumId = getText(entry, "AlbumId");
            const auto albumPoster = getText(entry, "AlbumPrimaryImageTag");
            if (safeItemId(albumId) && safeId(albumPoster)) {
                item.posterId = albumId;
                item.posterTag = albumPoster;
            }
        }
        const auto userData = entry.find("UserData");
        if (userData != entry.end() && userData->is_object()) {
            const auto position = getTicks(*userData, "PlaybackPositionTicks");
            item.playbackPositionSeconds = position / TicksPerSecond;
            const auto percentage = userData->find("PlayedPercentage");
            const double progress = percentage != userData->end() && percentage->is_number()
                ? percentage->get<double>()
                : duration > 0 ? 100 * position / duration : 0;
            item.progress = static_cast<int>(std::clamp(progress, 0.0, 100.0));
            item.unwatched = getIndex(*userData, "UnplayedItemCount").value_or(-1);
            item.played = getFlag(*userData, "Played");
            item.favorite = getFlag(*userData, "IsFavorite");
        }
        if (item.type == "Episode") {
            const auto& seriesId = item.seriesId;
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
                item.playbackPositionSeconds = 0;
                item.thumbnailTag.clear();
                item.backdropTag.clear();
                item.unwatched = -1;
                item.episodeNumber = -1;
                item.played = false;
                item.favorite = false;
                item.posterId = seriesId;
                item.posterTag = seriesPoster;
                item.seriesId.clear();
                item.seasonNumber = -1;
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

Page itemsPage(const Session& session, const std::string& parent, int start, int limit,
               const std::string& search, Sort sort, const std::atomic<bool>* cancelled)
{
    if ((!parent.empty() && !safeItemId(parent)) || !safeItemId(session.userId))
        throw Error("Jellyfin returned an invalid library ID.");
    std::string target = "/Items?UserId=" + session.userId +
        "&StartIndex=" + std::to_string(start) + "&Limit=" + std::to_string(limit) +
        "&Fields=Overview&EnableTotalRecordCount=true&EnableUserData=true"
        "&EnableImages=true&EnableImageTypes=Primary,Backdrop";
    if (!parent.empty())
        target += "&ParentId=" + parent;
    else
        target += "&IncludeItemTypes=Movie,Series,Episode,MusicAlbum,MusicArtist,Audio,MusicVideo,Video";

    if (!search.empty()) {
        if (search.size() > 512)
            throw Error("The search query is too long.");
        std::unique_ptr<char, decltype(&curl_free)> encoded(
            curl_easy_escape(nullptr, search.data(), static_cast<int>(search.size())), curl_free);
        if (!encoded)
            throw Error("Could not encode the search query.");
        target += "&Recursive=true&SearchTerm=";
        target += encoded.get();
    }

    switch (sort) {
        case Sort::Default:
            if (search.empty())
                target += "&SortBy=IndexNumber,SortName&SortOrder=Ascending";
            break;
        case Sort::Name:
            target += "&SortBy=SortName&SortOrder=Ascending";
            break;
        case Sort::Newest:
            target += "&SortBy=DateCreated&SortOrder=Descending";
            break;
        case Sort::Year:
            target += "&SortBy=ProductionYear&SortOrder=Descending";
            break;
        case Sort::Rating:
            target += "&SortBy=CommunityRating&SortOrder=Descending";
            break;
    }
    return readPage(request(session, target, nullptr, false, cancelled));
}

void setUserFlag(const Session& session, const Item& item, const char* route, bool enabled)
{
    if (!safeItemId(item.id) || !safeItemId(session.userId) || !safeId(session.token) ||
        !safeId(session.deviceId) || !session.server.starts_with("https://"))
        throw Error("Jellyfin returned an invalid item or user ID.");
    const std::string body;
    transfer(session, "/Users/" + session.userId + route + item.id, enabled ? &body : nullptr,
             "Accept: application/json", MaxResponse, nullptr, 8000, enabled ? nullptr : "DELETE");
}

} // namespace

void releaseConnections()
{
    delete std::exchange(cacheSlot(), nullptr);
}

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
    if (!safeId(session.userId) || !safeId(session.token)) {
        diagnostics::log("jellyfin", "invalid_login_response");
        throw Error("Jellyfin returned an invalid sign-in response.");
    }
    return session;
}

std::optional<SavedLogin> loadLogin()
{
    FILE* file = std::fopen(LoginPath, "rb");
    if (!file && errno == ENOENT)
        file = std::fopen(BackupLoginPath, "rb");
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
    bool installed = written && closed && std::rename(TempLoginPath, LoginPath) == 0;
    // libnx cannot rename over an existing file, so keep the previous login until replacement succeeds.
    if (!installed && written && closed && errno == EEXIST &&
        (::unlink(BackupLoginPath) == 0 || errno == ENOENT) &&
        std::rename(LoginPath, BackupLoginPath) == 0) {
        installed = std::rename(TempLoginPath, LoginPath) == 0;
        if (!installed)
            std::rename(BackupLoginPath, LoginPath);
    }
    if (!installed) {
        ::unlink(TempLoginPath);
        throw Error("Could not save the login to the SD card.");
    }
    ::unlink(BackupLoginPath);
}

void forgetLogin()
{
    if (::unlink(BackupLoginPath) != 0 && errno != ENOENT)
        throw Error("Could not remove the saved login from the SD card.");
    const bool removed = ::unlink(LoginPath) == 0 || errno == ENOENT;
    const bool removedTemp = ::unlink(TempLoginPath) == 0 || errno == ENOENT;
    if (!removed || !removedTemp)
        throw Error("Could not remove the saved login from the SD card.");
}

Page libraries(const Session& session, const std::atomic<bool>* cancelled)
{
    return readPage(request(session, "/UserViews?UserId=" + session.userId, nullptr, false, cancelled));
}

std::vector<Item> resumeItems(const Session& session, int limit, const std::atomic<bool>* cancelled)
{
    return readPage(request(session, "/UserItems/Resume?UserId=" + session.userId +
        "&Fields=Overview&EnableImages=true&EnableImageTypes=Primary,Backdrop&Limit=" + std::to_string(limit) +
        "&MediaTypes=Video&EnableUserData=true&EnableTotalRecordCount=false", nullptr, false, cancelled)).items;
}

HomeFeed homeFeed(const Session& session, int shelfSize)
{
    HomeFeed feed;
    const auto count = static_cast<std::size_t>(std::clamp(shelfSize, 3, 10));
    const auto limit = "&Limit=" + std::to_string(count);
    const auto common = "UserId=" + session.userId +
        "&Fields=Overview&EnableImages=true&EnableImageTypes=Primary,Backdrop";
    auto load = [&](Shelf& shelf, auto fetch) {
        try {
            shelf.items = fetch();
            if (shelf.items.size() > count)
                shelf.items.resize(count);
        } catch (const Error& error) {
            if (error.status == 401)
                throw;
            shelf.unavailable = true;
        }
    };

    load(feed.resume, [&] {
        return resumeItems(session, static_cast<int>(count));
    });
    load(feed.nextUp, [&] {
        return readPage(request(session, "/Shows/NextUp?" + common + limit +
            "&EnableResumable=false&EnableUserData=true&EnableTotalRecordCount=false")).items;
    });
    load(feed.movies, [&] {
        return readItems(request(session, "/Items/Latest?" + common + limit +
            "&IncludeItemTypes=Movie&GroupItems=false", nullptr, true));
    });
    load(feed.series, [&] {
        auto series = readItems(request(session, "/Items/Latest?" + common +
            "&Limit=" + std::to_string(count * 4) + "&IncludeItemTypes=Series,Episode&GroupItems=false", nullptr, true), true);
        if (series.size() < count) {
            // Many recently added episodes may all belong to the same series.
            try {
                auto recentlyAdded = readItems(request(session, "/Items/Latest?" + common + limit +
                    "&IncludeItemTypes=Series&GroupItems=false", nullptr, true));
                for (auto& item : recentlyAdded) {
                    if (series.size() == count)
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
        return readPage(request(session, "/Items?" + common + limit +
            "&IsFavorite=true&Recursive=true&IncludeItemTypes=Movie,Series,Episode"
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
            try {
                // Current servers return the original profile image, without resizing.
                feed.avatar = transfer(session, "/UserImage?userId=" + session.userId + "&format=Jpg",
                    nullptr, "Accept: image/jpeg, image/png", 1024 * 1024);
            } catch (const Error& error) {
                if (error.status != 404)
                    throw;
                // Older Jellyfin versions expose only the legacy image route.
                feed.avatar = transfer(session, "/Users/" + session.userId +
                    "/Images/Primary?maxWidth=96&maxHeight=96&quality=85&format=Jpg",
                    nullptr, "Accept: image/jpeg, image/png", 1024 * 1024);
            }
        } catch (const Error&) {
            // Jellyfin returns 404 for accounts without an avatar.
        }
    }
    return feed;
}

Page children(const Session& session, const std::string& parent, int start, int limit,
              const std::string& search, Sort sort, const std::atomic<bool>* cancelled)
{
    if (parent.empty())
        throw Error("Jellyfin returned an invalid library ID.");
    return itemsPage(session, parent, start, limit, search, sort, cancelled);
}

Page searchAll(const Session& session, int start, int limit, const std::string& search, Sort sort,
               const std::atomic<bool>* cancelled)
{
    return search.empty() ? Page{} : itemsPage(session, {}, start, limit, search, sort, cancelled);
}

Page playlistTracks(const Session& session, const std::string& id, int start, int limit,
                    const std::atomic<bool>* cancelled)
{
    if (!safeItemId(id) || !safeItemId(session.userId) || start < 0 || start > 1'000'000 ||
        limit < 1 || limit > 100)
        throw Error("Invalid Jellyfin playlist request.");
    auto page = readPage(request(session, "/Playlists/" + id + "/Items?UserId=" + session.userId +
        "&StartIndex=" + std::to_string(start) + "&Limit=" + std::to_string(limit) +
        "&Fields=Overview&EnableUserData=true", nullptr, false, cancelled));
    for (std::size_t i = 0; i < page.items.size(); ++i)
        page.items[i].queuePosition = start + static_cast<int>(i);
    return page;
}

std::optional<Item> nextEpisode(const Session& session, const Item& current,
                                const std::atomic<bool>* cancelled)
{
    if (current.type != "Episode" || current.folder)
        return std::nullopt;
    if (!safeItemId(current.id) || !safeItemId(session.userId))
        throw Error("Jellyfin returned an invalid item or user ID.");

    auto seriesId = current.seriesId;
    auto season = current.seasonNumber;
    if (seriesId.empty() || season < 0) {
        const auto details = request(session, "/Items/" + current.id + "?UserId=" + session.userId,
                                     nullptr, false, cancelled);
        if (seriesId.empty())
            seriesId = getText(details, "SeriesId");
        season = getIndex(details, "ParentIndexNumber").value_or(season);
    }
    if (!safeItemId(seriesId))
        return std::nullopt;

    const auto target = "/Shows/" + seriesId + "/Episodes?UserId=" + session.userId +
        "&StartItemId=" + current.id + "&IsMissing=false&Fields=Overview&EnableUserData=true"
        "&EnableImages=true&EnableImageTypes=Primary,Backdrop";
    // Jellyfin includes the starting episode in the ordered result.
    constexpr int limit = 16;
    for (int start = 1; ; start += limit) {
        auto page = readPage(request(session, target + "&StartIndex=" + std::to_string(start) +
                                     "&Limit=" + std::to_string(limit), nullptr, false, cancelled));
        for (auto& item : page.items) {
            if (item.type == "Episode" && !item.folder && item.id != current.id &&
                (season <= 0 || item.seasonNumber != 0))
                return std::move(item);
        }
        if (page.items.size() < limit || start + limit >= page.total)
            return std::nullopt;
    }
}

Item itemById(const Session& session, const std::string& id, const std::atomic<bool>* cancelled)
{
    if (!safeItemId(id) || !safeItemId(session.userId))
        throw Error("Invalid Jellyfin item or user ID.");
    const auto document = request(session, "/Items/" + id + "?UserId=" + session.userId,
                                  nullptr, false, cancelled);
    auto items = readItems(Json::array({document}));
    const auto canonical = [](std::string value) {
        std::erase(value, '-');
        for (auto& c : value)
            if (c >= 'A' && c <= 'F') c += 'a' - 'A';
        return value;
    };
    if (items.size() != 1 || canonical(items.front().id) != canonical(id))
        throw Error("Jellyfin returned an invalid item.");
    return std::move(items.front());
}

std::vector<MediaSegment> mediaSegments(const Session& session, const Item& item,
                                      const std::atomic<bool>* cancelled)
{
    if (!safeItemId(item.id))
        throw Error("Invalid Jellyfin item ID.");
    Json document;
    try {
        document = request(session, "/MediaSegments/" + item.id, nullptr, false, cancelled);
    } catch (const Error& error) {
        if (error.status == 404)
            return {};
        throw;
    }
    std::vector<MediaSegment> result;
    const auto entries = document.find("Items");
    if (entries == document.end() || !entries->is_array())
        return result;
    for (const auto& entry : *entries) {
        if (!entry.is_object() || result.size() >= 256)
            continue;
        const auto start = getUnsigned(entry, "StartTicks");
        const auto end = getUnsigned(entry, "EndTicks");
        auto type = getText(entry, "Type");
        if (!start || !end || *end <= *start || *end > 30ULL * 24 * 3600 * TicksPerSecond ||
            (type != "Intro" && type != "Outro" && type != "Recap" &&
             type != "Preview" && type != "Commercial"))
            continue;
        auto id = getText(entry, "Id");
        if (!safeItemId(id))
            continue;
        result.push_back({std::move(id), std::move(type),
            static_cast<double>(*start) / TicksPerSecond, static_cast<double>(*end) / TicksPerSecond});
    }
    std::ranges::stable_sort(result, {}, &MediaSegment::startSeconds);
    return result;
}

std::string chapterImage(const Session& session, const Item& item, const Chapter& chapter,
                         const std::atomic<bool>* cancelled)
{
    if (!safeItemId(item.id) || chapter.index < 0 || chapter.index >= 4096 || !safeId(chapter.imageTag))
        return {};
    try {
        return transfer(session, "/Items/" + item.id + "/Images/Chapter/" + std::to_string(chapter.index) +
            "?tag=" + chapter.imageTag + "&maxWidth=320&maxHeight=180&quality=80&format=Jpg",
            nullptr, "Accept: image/jpeg, image/png", 256 * 1024, cancelled);
    } catch (const Error& error) {
        if (error.status == 404)
            return {};
        throw;
    }
}

std::string trickplayImage(const Session& session, const Item& item, const Trickplay& trickplay,
                          int page, const std::atomic<bool>* cancelled)
{
    if (!safeItemId(item.id) || !validTrickplay(trickplay) || page < 0)
        return {};
    const int perPage = trickplay.tileWidth * trickplay.tileHeight;
    if (page >= (trickplay.thumbnailCount + perPage - 1) / perPage)
        return {};
    try {
        // Reconstruct the endpoint from validated IDs and dimensions; metadata
        // cannot provide arbitrary download URLs or request headers.
        return transfer(session, "/Videos/" + item.id + "/Trickplay/" + std::to_string(trickplay.width) +
            "/" + std::to_string(page) + ".jpg?mediaSourceId=" + trickplay.mediaSourceId,
            nullptr, "Accept: image/jpeg", 4 * 1024 * 1024, cancelled);
    } catch (const Error& error) {
        if (error.status == 404)
            return {};
        throw;
    }
}

void syncOfflineProgress(const Session& session, const Item& item, double seconds, bool played)
{
    if (!safeItemId(item.id) || !safeItemId(session.userId) || !std::isfinite(seconds) ||
        seconds < 0 || seconds >= std::numeric_limits<std::int64_t>::max() / TicksPerSecond)
        throw Error("Invalid offline playback progress.");
    const auto body = Json{{"ItemId", item.id}, {"PositionTicks", std::llround(seconds * TicksPerSecond)},
        {"Failed", false}}.dump();
    // Actual completed offline playback: no fabricated playback-start session.
    transfer(session, "/Sessions/Playing/Stopped", &body, "Accept: application/json", MaxResponse);
    if (played)
        setPlayed(session, item, true);
}

MediaDetails mediaDetails(const Session& session, const Item& item, const std::atomic<bool>* cancelled)
{
    if (!safeItemId(item.id) || !safeId(session.userId))
        throw Error("Jellyfin returned an invalid item or user ID.");

    const auto document = request(session, "/Items/" + item.id + "?UserId=" + session.userId,
                                  nullptr, false, cancelled);
    MediaDetails result;
    result.overview = getText(document, "Overview");
    if (result.overview.empty())
        result.overview = item.overview;
    result.seriesName = getText(document, "SeriesName");
    if (result.seriesName.empty())
        result.seriesName = item.seriesName;
    result.originalTitle = getText(document, "OriginalTitle");
    result.officialRating = getText(document, "OfficialRating");
    result.year = getNumber(document, "ProductionYear");
    if (result.year == 0)
        result.year = item.year;
    if (const auto rating = document.find("CommunityRating");
        rating != document.end() && rating->is_number() && *rating >= 0 && *rating <= 10)
        result.communityRating = rating->get<double>();
    result.backdropTag = readBackdropTag(document);
    if (result.backdropTag.empty())
        result.backdropTag = item.backdropTag;
    result.unwatched = item.unwatched;
    result.played = item.played;
    result.favorite = item.favorite;
    if (const auto userData = document.find("UserData"); userData != document.end() && userData->is_object()) {
        result.unwatched = getIndex(*userData, "UnplayedItemCount").value_or(result.unwatched);
        result.played = getFlag(*userData, "Played", result.played);
        result.favorite = getFlag(*userData, "IsFavorite", result.favorite);
        result.playbackPositionSeconds = getTicks(*userData, "PlaybackPositionTicks") / TicksPerSecond;
    }
    if (const auto trailers = document.find("RemoteTrailers");
        trailers != document.end() && trailers->is_array()) {
        for (const auto& trailer : *trailers) {
            if (!trailer.is_object())
                continue;
            result.trailerUrl = httpsTrailer(trailer);
            if (!result.trailerUrl.empty())
                break;
        }
    }
    result.seasonNumber = getIndex(document, "ParentIndexNumber");
    result.episodeNumber = getIndex(document, "IndexNumber");
    constexpr std::uint64_t ticksPerMinute = 60 * TicksPerSecond;
    if (const auto ticks = getUnsigned(document, "RunTimeTicks"); ticks && *ticks > 0) {
        result.runtimeSeconds = static_cast<double>(*ticks) / TicksPerSecond;
        const auto minutes = *ticks / ticksPerMinute + (*ticks % ticksPerMinute >= ticksPerMinute / 2);
        if (minutes <= std::numeric_limits<int>::max())
            result.runtimeMinutes = static_cast<int>(std::max<std::uint64_t>(1, minutes));
    }

    if (const auto chapters = document.find("Chapters"); chapters != document.end() && chapters->is_array()) {
        for (std::size_t i = 0; i < std::min<std::size_t>(chapters->size(), 4096); ++i) {
            const auto& entry = (*chapters)[i];
            if (!entry.is_object())
                continue;
            const auto ticks = getUnsigned(entry, "StartPositionTicks");
            if (!ticks || *ticks > 30ULL * 24 * 3600 * TicksPerSecond)
                continue;
            const double seconds = static_cast<double>(*ticks) / TicksPerSecond;
            if ((result.runtimeSeconds > 0 && seconds >= result.runtimeSeconds) ||
                (!result.chapters.empty() && seconds < result.chapters.back().startSeconds))
                continue;
            auto name = getText(entry, "Name");
            if (name.empty())
                name = "Chapter " + std::to_string(i + 1);
            auto tag = getText(entry, "ImageTag");
            if (!safeId(tag))
                tag.clear();
            result.chapters.push_back({static_cast<int>(i), std::move(name), std::move(tag), seconds});
        }
    }

    if (const auto sources = document.find("Trickplay"); sources != document.end() && sources->is_object()) {
        for (auto source = sources->begin(); source != sources->end() && result.trickplay.size() < 64; ++source) {
            if (!safeId(source.key()) || !source->is_object())
                continue;
            for (auto size = source->begin(); size != source->end() && result.trickplay.size() < 64; ++size) {
                if (!size->is_object())
                    continue;
                Trickplay value{source.key(), getNumber(*size, "Width"), getNumber(*size, "Height"),
                    getNumber(*size, "TileWidth"), getNumber(*size, "TileHeight"),
                    getNumber(*size, "ThumbnailCount"), getNumber(*size, "Interval")};
                if (validTrickplay(value) && size.key() == std::to_string(value.width))
                    result.trickplay.push_back(std::move(value));
            }
        }
    }

    if (const auto people = document.find("People"); people != document.end() && people->is_array()) {
        for (const auto& person : *people) {
            if (!person.is_object())
                continue;
            Person entry{getText(person, "Id"), getText(person, "Name"), getText(person, "Role"),
                getText(person, "Type"), getText(person, "PrimaryImageTag")};
            if (entry.name.empty())
                continue;
            if (!safeItemId(entry.id) || !safeId(entry.posterTag))
                entry.posterTag.clear();
            if (entry.type == "Actor" || entry.type == "GuestStar")
                result.cast.push_back(entry.role.empty() ? entry.name : entry.name + " as " + entry.role);
            result.people.push_back(std::move(entry));
        }
    }

    if (const auto sources = document.find("MediaSources"); sources != document.end() && sources->is_array()) {
        for (const auto& source : *sources) {
            if (source.is_object())
                result.versions.push_back(readMediaVersion(source, item.name));
        }
    }
    if (result.versions.empty()) {
        auto version = readMediaVersion(document, item.name);
        if (!version.container.empty() || !version.videoCodec.empty() || version.size ||
            !version.audio.empty() || !version.subtitles.empty())
            result.versions.push_back(std::move(version));
    }
    return result;
}

bool isTextSubtitle(const MediaTrack& track)
{
    constexpr std::string_view codecs[]{"srt", "subrip", "ass", "ssa", "mov_text", "webvtt", "vtt", "text"};
    return track.index >= 0 && std::ranges::find(codecs, track.codec) != std::end(codecs);
}

std::optional<int> preferredTextSubtitle(const MediaVersion& version, std::string_view language)
{
    if (language == "off")
        return std::nullopt;
    const auto* track = preferredTrack(version.subtitles, language);
    if (track && isTextSubtitle(*track))
        return track->index;
    return std::nullopt;
}

std::string textSubtitle(const Session& session, const Item& item, const MediaVersion& version,
                         int index, const std::atomic<bool>* cancelled)
{
    if (!safeItemId(item.id) || !safeItemId(version.id) ||
        !safeId(session.token) || !safeId(session.deviceId))
        throw Error("The selected media track is unavailable.");
    const auto track = std::ranges::find(version.subtitles, index, &MediaTrack::index);
    if (track == version.subtitles.end() || !isTextSubtitle(*track))
        throw Error("The selected media track is unavailable.");

    auto connection = session;
    connection.server = serverUrl(session.server);
    if (!connection.server.starts_with("https://"))
        throw Error("Video playback requires HTTPS.");
    auto body = transfer(connection, "/Videos/" + item.id + "/" + version.id + "/Subtitles/" +
                         std::to_string(index) + "/0/Stream.srt?CopyTimestamps=true",
                         nullptr, "Accept: application/x-subrip, text/plain, application/octet-stream",
                         1024 * 1024, cancelled);
    if (body.find("-->") == std::string::npos || body.find('\0') != std::string::npos)
        throw Error("The selected media track is unavailable.");
    return body;
}

VideoSource videoSource(const Session& session, const Item& item, const MediaVersion* version,
                        const std::string& audio, const std::string& subtitles, const VideoOptions& options)
{
    const bool video = item.type == "Movie" || item.type == "Episode" || item.type == "Video" ||
                       item.type == "MusicVideo";
    if (!video || item.folder || !safeItemId(item.id) ||
        !safeId(session.deviceId) || !safeId(session.token))
        throw Error("Choose a playable Jellyfin video.");
    const auto base = serverUrl(session.server);
    if (!base.starts_with("https://"))
        throw Error("Video playback requires HTTPS.");
    if (options.videoBitrate < VideoBitrateOriginal || !std::isfinite(options.startSeconds) || options.startSeconds < 0 ||
        options.startSeconds >= std::numeric_limits<std::int64_t>::max() / TicksPerSecond)
        throw Error("Invalid Jellyfin playback bitrate or starting position.");

    const auto selectTrack = [version](auto member, std::optional<int> index, const std::string& language) {
        if (index) {
            if (*index < -1 || (*index >= 0 &&
                (!version || std::ranges::find(version->*member, *index, &MediaTrack::index) == (version->*member).end())))
                throw Error("The selected media track is unavailable.");
            return index;
        }
        if (version)
            if (const auto* track = preferredTrack(version->*member, language))
                return std::optional<int>{track->index};
        return std::optional<int>{};
    };

    const auto audioIndex = selectTrack(&MediaVersion::audio, options.audioIndex, audio);
    const auto subtitleIndex = selectTrack(&MediaVersion::subtitles,
        subtitles == "off" && !options.subtitleIndex ? -1 : options.subtitleIndex, subtitles);
    const bool disableServerSubtitles = options.clientSubtitlesOnly || options.separateSubtitle;
    const bool burnSubtitles = !disableServerSubtitles && subtitleIndex && *subtitleIndex >= 0;
    const bool seeking = options.startSeconds > 0;
    const bool original = options.videoBitrate == VideoBitrateOriginal;
    const bool canCopy = !burnSubtitles && !seeking;
    const bool canCopyAudio = canCopy || (burnSubtitles && version && !version->audio.empty() &&
        std::ranges::all_of(version->audio, [audioIndex](const MediaTrack& track) {
            if (audioIndex && track.index != *audioIndex)
                return true;
            return track.index >= 0 && track.codec == "aac" && track.channels > 0 && track.channels <= 2;
        }));
    // Jellyfin uses the playback ID when reusing progressive transcodes.
    static const auto launch = std::chrono::system_clock::now().time_since_epoch().count();
    static std::atomic<std::uint64_t> streamId{0};
    char playSessionId[33];
    std::snprintf(playSessionId, sizeof(playSessionId), "%016llx%016llx",
                  static_cast<unsigned long long>(launch),
                  static_cast<unsigned long long>(streamId.fetch_add(1, std::memory_order_relaxed)));
    auto url = base + "/Videos/" + item.id + "/stream.mp4"
        "?Static=false&VideoCodec=h264&AudioCodec=aac&EnableAutoStreamCopy=true"
        "&AudioBitRate=160000&MaxAudioChannels=2&MaxVideoBitDepth=8";
    url += canCopyAudio ? "&AllowAudioStreamCopy=true" : "&AllowAudioStreamCopy=false";
    url += canCopy ? "&AllowVideoStreamCopy=true" : "&AllowVideoStreamCopy=false";
    url += "&PlaySessionId=";
    url += playSessionId;
    if (!original)
        url += "&MaxWidth=1280&MaxHeight=720&MaxFramerate=30";
    // Progressive stream copy starts from a keyframe. A seek or burned subtitle can require encoding.
    int bitrate = options.videoBitrate;
    if (original && (!canCopy || !version || version->videoCodec != "h264"))
        bitrate = version && version->videoBitrate > 0 ? version->videoBitrate : VideoBitrateDefault;
    if (bitrate > VideoBitrateAuto)
        url += "&VideoBitRate=" + std::to_string(bitrate);
    const auto sourceId = version && safeItemId(version->id) ? version->id : item.id;
    if (version && safeItemId(version->id))
        url += "&MediaSourceId=" + sourceId;
    if (seeking)
        url += "&StartTimeTicks=" + std::to_string(std::llround(options.startSeconds * TicksPerSecond));
    if (audioIndex && *audioIndex >= 0)
        url += "&AudioStreamIndex=" + std::to_string(*audioIndex);
    if (disableServerSubtitles)
        url += "&SubtitleStreamIndex=-1";
    else if (subtitleIndex)
        url += (burnSubtitles ? "&SubtitleMethod=Encode&SubtitleStreamIndex=" : "&SubtitleStreamIndex=") +
            std::to_string(*subtitleIndex);
    return {std::move(url), authorizationFor(session), false, playSessionId, sourceId,
            audioIndex, options.clientSubtitlesOnly && !options.separateSubtitle ? std::optional<int>{-1} : subtitleIndex,
            {}, {}};
}

VideoSource negotiateVideoSource(const Session& session, const Item& item, const MediaVersion* version,
                                 const std::string& audio, const std::string& subtitles, const VideoOptions& options)
{
    auto fallback = videoSource(session, item, version, audio, subtitles, options);
    if (!version || options.videoBitrate != VideoBitrateOriginal ||
        (version->container != "mp4" && version->container != "mkv") ||
        (version->videoCodec != "h264" && version->videoCodec != "hevc") || version->width <= 0 || version->width > 1920 ||
        version->height <= 0 || version->height > 1080 ||
        std::ranges::none_of(version->audio, [](const MediaTrack& track) {
            return track.codec == "aac" && track.channels > 0 && track.channels <= 2;
        }))
        return fallback;

    // Native H.264 and HEVC, including Main10, share the NVTEGRA render path.
    Json payload{{"MediaSourceId", fallback.mediaSourceId}, {"EnableDirectPlay", true},
        {"EnableDirectStream", false}, {"EnableTranscoding", false}, {"MaxAudioChannels", 2},
        {"StartTimeTicks", std::llround(options.startSeconds * TicksPerSecond)},
        {"DeviceProfile", {{"MaxStreamingBitrate", VideoBitrateDefault}, {"MaxStaticBitrate", VideoBitrateDefault},
            {"DirectPlayProfiles", Json::array({
            {{"Type", "Video"}, {"Container", version->container}, {"VideoCodec", version->videoCodec}, {"AudioCodec", "aac"}}})},
            {"SubtitleProfiles", Json::array({
                {{"Format", "mov_text"}, {"Method", "Embed"}},
                {{"Format", "subrip"}, {"Method", "Embed"}},
                {{"Format", "ass"}, {"Method", "Embed"}}})}}}};
    if (fallback.audioIndex)
        payload["AudioStreamIndex"] = *fallback.audioIndex;
    if (options.clientSubtitlesOnly || options.separateSubtitle)
        payload["SubtitleStreamIndex"] = -1;
    else if (fallback.subtitleIndex)
        payload["SubtitleStreamIndex"] = *fallback.subtitleIndex;
    try {
        const auto base = serverUrl(session.server);
        const auto body = payload.dump();
        const auto document = request(session, "/Items/" + item.id + "/PlaybackInfo", &body);
        const auto playSessionId = getText(document, "PlaySessionId");
        const auto sources = document.find("MediaSources");
        if (!safeId(playSessionId) || sources == document.end() || !sources->is_array())
            return fallback;
        for (const auto& source : *sources) {
            if (!source.is_object() || getText(source, "Id") != fallback.mediaSourceId ||
                !getFlag(source, "SupportsDirectPlay") || getFlag(source, "IsRemote") ||
                getFlag(source, "RequiresOpening"))
                continue;

            // Construct a local route, never pass server-provided URLs to the authenticated player.
            auto url = base + "/Videos/" + item.id + "/stream." + version->container + "?Static=true&MediaSourceId=" +
                       fallback.mediaSourceId + "&PlaySessionId=" + playSessionId;
            auto subtitleIndex = fallback.subtitleIndex;
            if (options.clientSubtitlesOnly && !options.separateSubtitle) {
                subtitleIndex = options.subtitleIndex;
                if (!subtitleIndex && subtitles == "off")
                    subtitleIndex = -1;
                if (!subtitleIndex)
                    if (const auto* track = preferredTrack(version->subtitles, subtitles))
                        subtitleIndex = track->index;
            }
            return {std::move(url), std::move(fallback.authorization), true, playSessionId,
                    std::move(fallback.mediaSourceId), fallback.audioIndex, subtitleIndex,
                    getIndex(source, "DefaultAudioStreamIndex"), getIndex(source, "DefaultSubtitleStreamIndex")};
        }
    } catch (const Error& error) {
        diagnostics::log("video", "playback_negotiation_failed", error.status);
    }
    return fallback;
}

void reportVideoPlayback(const Session& session, const Item& item, const VideoSource& source,
                         PlaybackEvent event, double seconds, bool paused, const VideoOptions& options)
{
    if (!safeItemId(item.id) || !safeItemId(source.mediaSourceId) || !safeId(source.playSessionId) ||
        !safeId(session.token) || !safeId(session.deviceId) || !std::isfinite(seconds) ||
        seconds < 0 || seconds >= std::numeric_limits<std::int64_t>::max() / TicksPerSecond)
        throw Error("Invalid Jellyfin playback report.");

    auto connection = session;
    connection.server = serverUrl(session.server);
    if (!connection.server.starts_with("https://"))
        throw Error("Video playback requires HTTPS.");
    Json payload{{"ItemId", item.id}, {"MediaSourceId", source.mediaSourceId},
        {"PlaySessionId", source.playSessionId}, {"PositionTicks", std::llround(seconds * TicksPerSecond)},
        {"IsPaused", paused}, {"CanSeek", true}, {"PlayMethod", source.directPlay ? "DirectPlay" : "Transcode"}};
    if (const auto index = options.audioIndex ? options.audioIndex : source.audioIndex)
        payload["AudioStreamIndex"] = *index;
    if (const auto index = options.subtitleIndex ? options.subtitleIndex : source.subtitleIndex)
        payload["SubtitleStreamIndex"] = *index;
    const auto body = payload.dump();
    const char* endpoint = event == PlaybackEvent::Start ? "/Sessions/Playing" :
        event == PlaybackEvent::Progress ? "/Sessions/Playing/Progress" : "/Sessions/Playing/Stopped";
    transfer(connection, endpoint, &body, "Accept: application/json", MaxResponse, nullptr, 3000);
}

void setPlayed(const Session& session, const Item& item, bool played)
{
    setUserFlag(session, item, "/PlayedItems/", played);
}

void setFavorite(const Session& session, const Item& item, bool favorite)
{
    setUserFlag(session, item, "/FavoriteItems/", favorite);
}

std::optional<Item> themeSong(const Session& session, const Item& item)
{
    if (!safeItemId(item.id) || !safeItemId(session.userId))
        throw Error("Jellyfin returned an invalid item or user ID.");
    const auto document = request(session, "/Items/" + item.id + "/ThemeSongs?UserId=" + session.userId);
    auto songs = readPage(document).items;
    auto track = std::ranges::find(songs, "Audio", &Item::type);
    return track == songs.end() ? std::nullopt : std::optional<Item>{std::move(*track)};
}

std::string audioStream(const Session& session, const Item& item, const std::atomic<bool>& cancelled)
{
    if (item.type != "Audio" || !safeItemId(item.id))
        throw Error("Choose a valid music track.");
    constexpr size_t maxAudio = 24 * 1024 * 1024;
    constexpr int sampleRate = 48000;
    const auto path = "/Audio/" + item.id + "/stream.mp3";
    if (!cancelled.load()) {
        try {
            const auto details = mediaDetails(session, item, &cancelled);
            for (const auto& version : details.versions) {
                if (version.container != "mp3" || version.audio.size() != 1 ||
                    version.size == 0 || version.size > maxAudio || !safeItemId(version.id))
                    continue;
                const auto& audio = version.audio.front();
                if (audio.codec != "mp3" || audio.sampleRate != sampleRate || audio.channels < 1 || audio.channels > 2)
                    continue;
                auto direct = transfer(session, path + "?Static=true&MediaSourceId=" + version.id,
                    nullptr, "Accept: audio/mpeg", maxAudio, &cancelled, 90000);
                if (!direct.empty()) {
                    diagnostics::log("jellyfin.audio", "original_stream_received");
                    return direct;
                }
                break;
            }
        } catch (const Error& error) {
            if (cancelled.load() || error.status == 401)
                throw;
        }
    }
    auto data = transfer(session, path + "?AudioCodec=mp3&AudioBitRate=192000&MaxAudioChannels=2"
                         "&EnableAutoStreamCopy=false&AudioSampleRate=" + std::to_string(sampleRate),
                         nullptr, "Accept: audio/mpeg", maxAudio, &cancelled, 90000);
    if (data.empty()) {
        diagnostics::log("jellyfin.audio", "empty_audio_stream");
        throw Error("Jellyfin returned an empty audio stream.");
    }
    diagnostics::log("jellyfin.audio", "compatible_stream_received");
    return data;
}

std::string lyrics(const Session& session, const Item& item, const std::atomic<bool>* cancelled)
{
    if (item.type != "Audio" || !safeItemId(item.id))
        throw Error("Choose a valid music track.");
    try {
        return transfer(session, "/Audio/" + item.id + "/Lyrics", nullptr, "Accept: application/json",
                        512 * 1024, cancelled);
    } catch (const Error& error) {
        if (error.status == 404)
            return {};
        throw;
    }
}

std::string poster(const Session& session, const std::string& itemId, const std::string& tag,
                   const std::atomic<bool>* cancelled)
{
    if (!safeId(itemId) || !safeId(tag) || itemId == "." || itemId == "..")
        return {};
    return transfer(session, "/Items/" + itemId + "/Images/Primary?tag=" + tag +
        "&maxWidth=240&maxHeight=360&quality=82&format=Jpg",
        nullptr, "Accept: image/jpeg, image/png", 256 * 1024, cancelled);
}

std::string backdrop(const Session& session, const std::string& itemId, const std::string& tag)
{
    if (!safeItemId(itemId) || !safeId(tag))
        return {};
    return transfer(session, "/Items/" + itemId + "/Images/Backdrop/0?tag=" + tag +
        "&maxWidth=720&maxHeight=400&quality=82&format=Jpg",
        nullptr, "Accept: image/jpeg, image/png", 768 * 1024);
}

void signOut(const Session& session)
{
    const std::string body;
    transfer(session, "/Sessions/Logout", &body, "Accept: application/json", MaxResponse);
}

} // namespace jellyfin
