// SPDX-License-Identifier: GPL-3.0-or-later
#include "jellyfin.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <memory>
#include <string_view>

namespace jellyfin {
namespace {

using Json = nlohmann::json;
constexpr size_t MaxResponse = 4 * 1024 * 1024;

bool safeId(std::string_view id)
{
    return !id.empty() && id.size() <= 128 && std::ranges::all_of(id, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

std::string serverBase(std::string server)
{
    const size_t scheme = server.starts_with("https://") ? 8 : server.starts_with("http://") ? 7 : 0;
    if (!scheme || server.size() <= scheme || server.size() > 1024 || server[scheme] == '/' ||
        server.find_first_of("@?#\\") != std::string::npos ||
        std::ranges::any_of(server, [](unsigned char c) { return c <= ' ' || c == 127; }))
        throw Error("Enter a full HTTP or HTTPS server URL with no credentials or query.");

    while (server.back() == '/')
        server.pop_back();
    return server;
}

size_t receive(char* data, size_t size, size_t count, void* context) noexcept
{
    auto& body = *static_cast<std::string*>(context);
    if (size && count > (MaxResponse - body.size()) / size)
        return 0;
    const size_t bytes = size * count;
    try {
        body.append(data, bytes);
    } catch (...) {
        return 0;
    }
    return bytes;
}

Json request(const Session& session, const std::string& target, const std::string* post = nullptr)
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

    addHeader("Accept: application/json");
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
    std::string body;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 8000L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &body);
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

    if (target == "/Sessions/Logout")
        return {};
    auto document = Json::parse(body, nullptr, false);
    if (!document.is_object())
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

Page readPage(const Json& document)
{
    auto entries = document.find("Items");
    if (entries == document.end() || !entries->is_array())
        throw Error("The server did not return a Jellyfin library list.");

    Page page;
    page.total = getNumber(document, "TotalRecordCount");
    for (const auto& entry : *entries) {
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
        item.year = getNumber(entry, "ProductionYear");
        const auto folder = entry.find("IsFolder");
        item.folder = (folder != entry.end() && folder->is_boolean() && folder->get<bool>()) ||
                      item.type == "Series" || item.type == "Season" || item.type == "MusicAlbum" ||
                      item.type == "MusicArtist" || item.type == "BoxSet" || item.type == "Playlist";
        page.items.push_back(std::move(item));
    }
    return page;
}

} // namespace

void checkServer(const std::string& server)
{
    Session connection;
    connection.server = serverBase(server);
    const auto info = request(connection, "/System/Info/Public");
    if (getText(info, "ProductName").find("Jellyfin") == std::string::npos &&
        (getText(info, "Version").empty() || getText(info, "Id").empty()))
        throw Error("This address did not respond as a Jellyfin server.");
}

Session signIn(const std::string& server, const std::string& deviceId,
               const std::string& username, const std::string& password)
{
    Session session;
    session.server = serverBase(server);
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

Page libraries(const Session& session)
{
    return readPage(request(session, "/UserViews?UserId=" + session.userId));
}

Page children(const Session& session, const std::string& parent, int start, int limit)
{
    if (!safeId(parent))
        throw Error("Jellyfin returned an invalid library ID.");
    return readPage(request(session, "/Items?UserId=" + session.userId + "&ParentId=" + parent +
        "&StartIndex=" + std::to_string(start) + "&Limit=" + std::to_string(limit) +
        "&SortBy=IndexNumber,SortName&SortOrder=Ascending&Fields=Overview&EnableTotalRecordCount=true"));
}

void signOut(const Session& session)
{
    const std::string body;
    request(session, "/Sessions/Logout", &body);
}

} // namespace jellyfin
