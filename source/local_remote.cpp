// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_remote.hpp"
#include "local_remote_page.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace jellyfin {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr std::size_t MaxHeader = 8192;
constexpr std::size_t MaxBody = 4096;
constexpr int PageSize = 50;

struct Socket {
    int fd = -1;
    explicit Socket(int value) : fd(value) {}
    ~Socket() { if (fd >= 0) ::close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
};

struct HttpError { int status; const char* message; };

bool nonblocking(int fd)
{
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool safeId(std::string_view value)
{
    return !value.empty() && value.size() <= 128 && value != "." && value != ".." &&
        std::ranges::all_of(value, [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        });
}

std::string lower(std::string value)
{
    for (auto& c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return value;
}

std::string trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return std::string(value.substr(first, value.find_last_not_of(" \t") - first + 1));
}

unsigned number(std::string_view value, unsigned maximum)
{
    unsigned result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || result > maximum)
        throw HttpError{400, "Invalid number."};
    return result;
}

int hex(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string decode(std::string_view text)
{
    std::string result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        unsigned char c = text[i];
        if (c == '%') {
            if (i + 2 >= text.size() || hex(text[i+1]) < 0 || hex(text[i+2]) < 0)
                throw HttpError{400, "Invalid query."};
            c = static_cast<unsigned char>((hex(text[i+1]) << 4) | hex(text[i+2]));
            i += 2;
        } else if (c == '+') c = ' ';
        if (c < 32 || c == 127) throw HttpError{400, "Invalid query."};
        result += static_cast<char>(c);
    }
    return result;
}

std::map<std::string, std::string> query(std::string_view value)
{
    std::map<std::string, std::string> fields;
    while (!value.empty()) {
        const auto end = value.find('&');
        const auto field = value.substr(0, end);
        const auto equals = field.find('=');
        if (equals == std::string_view::npos || fields.size() >= 3)
            throw HttpError{400, "Invalid query."};
        auto name = decode(field.substr(0, equals));
        auto content = decode(field.substr(equals + 1));
        if (name != "parent" && name != "search" && name != "start" && name != "resume")
            throw HttpError{400, "Invalid query."};
        if (!fields.emplace(std::move(name), std::move(content)).second)
            throw HttpError{400, "Duplicate query field."};
        if (end == std::string_view::npos) break;
        value.remove_prefix(end + 1);
    }
    return fields;
}

bool folder(const Item& item)
{
    return item.folder || item.type == "Series" || item.type == "Season" || item.type == "Playlist" ||
        item.type == "CollectionFolder" || item.type == "UserView" || item.type == "BoxSet" ||
        item.type == "MusicAlbum" || item.type == "MusicArtist" || item.type == "Folder";
}

const char* reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Content Too Large";
    case 429: return "Too Many Requests";
    default: return "Bad Gateway";
    }
}
} // namespace

struct LocalRemote::Impl {
    Session session;
    const std::string key;
    Socket listener{-1};
    std::uint16_t port = 0;
    std::atomic<bool> stopped{false};
    std::mutex mutex;
    std::deque<Json> pending;
    Json status = {{"active", false}, {"title", ""}, {"position", 0}, {"paused", false}};
    std::thread worker;

    Impl(Session value, std::string pairing, std::uint16_t requestedPort)
        : session(std::move(value)), key(std::move(pairing))
    {
        if (session.server.empty() || session.token.empty() || key.size() != 32 ||
            !std::ranges::all_of(key, [](unsigned char c) { return hex(c) >= 0; }))
            throw Error("Phone control requires a signed-in session and pairing key.");
#ifdef __SWITCH__
        const auto ip = static_cast<in_addr_t>(gethostid());
        if (ip == INADDR_ANY || ip == INADDR_NONE)
            throw Error("Connect the Switch to the network to start phone control.");
#endif
        listener.fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener.fd < 0 || listener.fd >= FD_SETSIZE || !nonblocking(listener.fd))
            throw Error("Could not create the phone control server.");
        const int reuse = 1;
        setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in bindAddress{};
        bindAddress.sin_family = AF_INET;
        bindAddress.sin_addr.s_addr = htonl(INADDR_ANY);
        bindAddress.sin_port = htons(requestedPort);
        if (::bind(listener.fd, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) < 0 ||
            ::listen(listener.fd, 4) < 0)
            throw Error("Could not start phone control on port 8080.");
        socklen_t size = sizeof(bindAddress);
        if (getsockname(listener.fd, reinterpret_cast<sockaddr*>(&bindAddress), &size) < 0)
            throw Error("Could not read the phone control server address.");
        port = ntohs(bindAddress.sin_port);
        worker = std::thread([this] { run(); });
    }

    ~Impl()
    {
        stopped = true;
        if (worker.joinable()) worker.join();
    }

    bool ready(int fd, bool writing, Clock::time_point deadline)
    {
        while (!stopped && Clock::now() < deadline) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(fd, &set);
            timeval timeout{0, 100000};
            const auto result = select(fd + 1, writing ? nullptr : &set, writing ? &set : nullptr, nullptr, &timeout);
            if (result > 0) return !stopped;
            if (result < 0 && errno != EINTR) return false;
        }
        return false;
    }

    bool receive(int fd, std::string& bytes, Clock::time_point deadline)
    {
        while (ready(fd, false, deadline)) {
            std::array<char, 2048> block{};
            const auto count = recv(fd, block.data(), block.size(), 0);
            if (count > 0) { bytes.append(block.data(), static_cast<std::size_t>(count)); return true; }
            if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) return false;
        }
        return false;
    }

    void respond(int fd, int code, const std::string& body, bool html = false)
    {
        const auto response = std::string("HTTP/1.1 ") + std::to_string(code) + " " + reason(code) +
            "\r\nContent-Type: " + (html ? "text/html" : "application/json") + "; charset=utf-8\r\n" +
            "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n" +
            "Cache-Control: no-store\r\nReferrer-Policy: no-referrer\r\nX-Content-Type-Options: nosniff\r\n" +
            "X-Frame-Options: DENY\r\nContent-Security-Policy: default-src 'self'; script-src 'self' 'unsafe-inline'; "
            "style-src 'self' 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'self'\r\n\r\n" + body;
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        std::size_t offset = 0;
        while (offset < response.size() && ready(fd, true, deadline)) {
#ifdef MSG_NOSIGNAL
            constexpr int flags = MSG_NOSIGNAL;
#else
            constexpr int flags = 0;
#endif
            const auto count = send(fd, response.data() + offset, response.size() - offset, flags);
            if (count > 0) offset += static_cast<std::size_t>(count);
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
        }
    }

    bool authorized(const std::string& value) const
    {
        const std::string expected = "Bearer " + key;
        if (value.size() != expected.size()) return false;
        unsigned difference = 0;
        for (std::size_t i = 0; i < value.size(); ++i)
            difference |= static_cast<unsigned char>(value[i]) ^ static_cast<unsigned char>(expected[i]);
        return difference == 0;
    }

    void validateHost(const std::map<std::string, std::string>& headers)
    {
        const auto found = headers.find("host");
        if (found == headers.end()) throw HttpError{400, "Host required."};
        const auto& host = found->second;
        const auto colon = host.find(':');
        in_addr address{};
        if (colon == std::string::npos || inet_pton(AF_INET, host.substr(0, colon).c_str(), &address) != 1 ||
            host.substr(colon + 1) != std::to_string(port))
            throw HttpError{403, "Use the Switch IP address and port."};
        if (const auto origin = headers.find("origin"); origin != headers.end() && origin->second != "http://" + host)
            throw HttpError{403, "Cross-origin requests are not allowed."};
    }

    Json browse(std::string_view arguments)
    {
        auto fields = query(arguments);
        const auto& parent = fields["parent"];
        const auto& search = fields["search"];
        const int start = fields.contains("start") ? static_cast<int>(number(fields["start"], 1000000)) : 0;
        if ((!parent.empty() && !safeId(parent)) || search.size() > 200 || (!parent.empty() && !search.empty()))
            throw HttpError{400, "Invalid browse request."};
        Page page;
        if (fields.contains("resume")) {
            if (fields["resume"] != "1" || !parent.empty() || !search.empty() || start != 0)
                throw HttpError{400, "Invalid resume request."};
            page.items = resumeItems(session, 10, &stopped);
            page.total = static_cast<int>(page.items.size());
        } else if (!search.empty()) page = searchAll(session, start, PageSize, search, Sort::Default, &stopped);
        else if (!parent.empty()) {
            const auto item = itemById(session, parent, &stopped);
            if (stopped) return Json::object();
            page = item.type == "Playlist" ? playlistTracks(session, parent, start, PageSize, &stopped)
                : children(session, parent, start, PageSize, {}, Sort::Default, &stopped);
        } else {
            page = libraries(session, &stopped);
            const auto count = page.items.size();
            page.total = static_cast<int>(count);
            const auto first = std::min(count, static_cast<std::size_t>(start));
            const auto last = std::min(count, first + PageSize);
            page.items = std::vector<Item>(page.items.begin() + first, page.items.begin() + last);
        }
        Json items = Json::array();
        for (const auto& item : page.items) {
            if (items.size() >= PageSize) break;
            const bool playable = item.type == "Movie" || item.type == "Episode" || item.type == "Video" ||
                item.type == "MusicVideo" || item.type == "Audio";
            items.push_back({{"id", item.id}, {"name", item.name}, {"type", item.type},
                {"folder", folder(item)}, {"playable", playable}});
            if (item.type == "Episode" && item.episodeNumber >= 0)
                items.back()["episodeNumber"] = item.episodeNumber;
            if (!item.collection.empty())
                items.back()["collectionType"] = item.collection;
        }
        return {{"items", std::move(items)}, {"total", page.total}};
    }

    Json command(const std::string& body)
    {
        const auto value = Json::parse(body, nullptr, false);
        if (!value.is_object() || !value.contains("command") || !value["command"].is_string())
            throw HttpError{400, "Invalid command."};
        const auto name = value["command"].get<std::string>();
        Json event;
        if (name == "Play" || name == "Resume") {
            if (!value.contains("id") || !value["id"].is_string() || !safeId(value["id"].get<std::string>()))
                throw HttpError{400, "Invalid media ID."};
            event = {{"MessageType", "Play"}, {"Data", {{"ItemIds", Json::array({value["id"]})}, {"PlayCommand", "PlayNow"}}}};
            if (name == "Resume")
                event["Data"]["ResumeFromBookmark"] = true;
        } else if (name == "SetAudioStreamIndex" || name == "SetSubtitleStreamIndex") {
            if (!value.contains("index") || !value["index"].is_number_integer() ||
                !value.contains("id") || !value["id"].is_string())
                throw HttpError{400, "Invalid track selection."};
            const auto& id = value["id"].get_ref<const std::string&>();
            const auto index = value["index"].get<double>();
            if (id.empty() || id.size() > 255 || index < (name == "SetSubtitleStreamIndex" ? -1 : 0) || index > 4096)
                throw HttpError{400, "Invalid track selection."};
            event = {{"MessageType", "GeneralCommand"}, {"Data", {{"Name", name}, {"ExpectedItemId", id},
                {"Arguments", {{"Index", std::to_string(static_cast<int>(index))}}}}}};
        } else {
            if (name != "PlayPause" && name != "Pause" && name != "Unpause" && name != "Stop" &&
                name != "NextTrack" && name != "PreviousTrack" && name != "Rewind" &&
                name != "FastForward" && name != "Seek") throw HttpError{400, "Unsupported command."};
            Json data = {{"Command", name}};
            if (name == "Seek") {
                if (!value.contains("seconds") || !value["seconds"].is_number()) throw HttpError{400, "Invalid seek."};
                const auto seconds = value["seconds"].get<double>();
                if (!std::isfinite(seconds) || seconds < 0 || seconds > 359999) throw HttpError{400, "Invalid seek."};
                data["SeekPositionTicks"] = static_cast<std::int64_t>(seconds * 10000000.0);
            }
            event = {{"MessageType", "Playstate"}, {"Data", std::move(data)}};
        }
        std::lock_guard lock(mutex);
        if (pending.size() >= 64) throw HttpError{429, "Command queue full. Try again shortly."};
        pending.push_back(std::move(event));
        return {{"queued", true}};
    }

    void serve(int fd)
    {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        std::string bytes;
        std::size_t split = std::string::npos;
        while ((split = bytes.find("\r\n\r\n")) == std::string::npos) {
            if (bytes.size() > MaxHeader) throw HttpError{413, "Headers too large."};
            if (!receive(fd, bytes, deadline)) throw HttpError{408, "Request timed out."};
        }
        if (split + 4 > MaxHeader) throw HttpError{413, "Headers too large."};
        const auto firstLine = bytes.find("\r\n");
        const auto line = bytes.substr(0, firstLine);
        const auto firstSpace = line.find(' '), lastSpace = line.rfind(' ');
        if (firstSpace == std::string::npos || firstSpace == lastSpace ||
            (line.substr(lastSpace + 1) != "HTTP/1.1" && line.substr(lastSpace + 1) != "HTTP/1.0"))
            throw HttpError{400, "Invalid request."};
        const auto method = line.substr(0, firstSpace);
        const auto target = line.substr(firstSpace + 1, lastSpace - firstSpace - 1);
        if (target.empty() || target.size() > 2048 || target.front() != '/' ||
            std::ranges::any_of(target, [](unsigned char c) { return c <= 32 || c == 127; }))
            throw HttpError{400, "Invalid request target."};
        std::map<std::string, std::string> headers;
        std::size_t position = firstLine + 2;
        while (position < split) {
            const auto end = bytes.find("\r\n", position);
            const auto header = std::string_view(bytes).substr(position, end - position);
            const auto colon = header.find(':');
            if (colon == std::string_view::npos || colon == 0) throw HttpError{400, "Invalid header."};
            auto name = lower(std::string(header.substr(0, colon)));
            if (!std::ranges::all_of(name, [](unsigned char c) { return (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-'; })) throw HttpError{400, "Invalid header name."};
            auto value = trim(header.substr(colon + 1));
            if (std::ranges::any_of(value, [](unsigned char c) { return (c < 32 && c != '\t') || c == 127; }))
                throw HttpError{400, "Invalid header value."};
            if (!headers.emplace(std::move(name), std::move(value)).second) throw HttpError{400, "Duplicate header."};
            position = end + 2;
        }
        validateHost(headers);
        if (headers.contains("transfer-encoding")) throw HttpError{400, "Transfer encoding is not supported."};
        const auto length = headers.contains("content-length") ? number(headers["content-length"], 1000000000) : 0;
        if (length > MaxBody) throw HttpError{413, "Request body too large."};
        if (method != "GET" && method != "POST") throw HttpError{405, "Method not allowed."};
        const auto separator = target.find('?');
        const auto path = target.substr(0, separator);
        const auto arguments = separator == std::string::npos ? std::string_view{} : std::string_view(target).substr(separator + 1);
        if (path == "/" && method == "GET") {
            if (length) throw HttpError{400, "Unexpected request body."};
            respond(fd, 200, std::string(LocalRemotePage), true);
            return;
        }
        if (!authorized(headers["authorization"])) throw HttpError{401, "Pairing required."};
        if (method == "GET" && length) throw HttpError{400, "Unexpected request body."};
        if (method == "GET" && path == "/api/status") {
            Json snapshot;
            { std::lock_guard lock(mutex); snapshot = status; }
            respond(fd, 200, snapshot.dump());
        } else if (method == "GET" && path == "/api/browse") {
            respond(fd, 200, browse(arguments).dump());
        } else if (method == "POST" && path == "/api/command") {
            const auto type = headers.find("content-type");
            if (type == headers.end() || (type->second != "application/json" && type->second != "application/json; charset=utf-8"))
                throw HttpError{400, "JSON content type required."};
            while (bytes.size() < split + 4 + length)
                if (!receive(fd, bytes, deadline)) throw HttpError{408, "Request timed out."};
            if (bytes.size() != split + 4 + length) throw HttpError{400, "Invalid body framing."};
            respond(fd, 202, command(bytes.substr(split + 4, length)).dump());
        } else throw HttpError{404, "Not found."};
    }

    void run() noexcept
    {
        while (!stopped) {
            if (!ready(listener.fd, false, Clock::now() + std::chrono::milliseconds(200))) continue;
            Socket client(::accept(listener.fd, nullptr, nullptr));
            if (client.fd < 0) continue;
            if (client.fd >= FD_SETSIZE || !nonblocking(client.fd)) continue;
            try { serve(client.fd); }
            catch (const HttpError& error) { respond(client.fd, error.status, Json{{"error", error.message}}.dump()); }
            catch (...) { respond(client.fd, 502, "{\"error\":\"Could not reach Jellyfin. Try again.\"}"); }
        }
    }
};

LocalRemote::LocalRemote(Session session, std::string pairingKey, std::uint16_t port)
    : impl(std::make_unique<Impl>(std::move(session), std::move(pairingKey), port)) {}
LocalRemote::~LocalRemote() = default;

std::string LocalRemote::address() const
{
    in_addr ip{};
#ifdef __SWITCH__
    ip.s_addr = static_cast<in_addr_t>(gethostid());
#else
    ip.s_addr = htonl(INADDR_LOOPBACK);
#endif
    std::array<char, INET_ADDRSTRLEN> text{};
    if (!inet_ntop(AF_INET, &ip, text.data(), text.size())) return {};
    return "http://" + std::string(text.data()) + ":" + std::to_string(impl->port);
}

std::string LocalRemote::pairingUrl() const { return address() + "/#pair=" + impl->key; }
const std::string& LocalRemote::pairingKey() const { return impl->key; }

std::vector<nlohmann::json> LocalRemote::poll(std::size_t limit)
{
    std::lock_guard lock(impl->mutex);
    const auto count = std::min(limit, impl->pending.size());
    std::vector<Json> result;
    result.reserve(count);
    while (result.size() < count) {
        result.push_back(std::move(impl->pending.front()));
        impl->pending.pop_front();
    }
    return result;
}

void LocalRemote::setStatus(nlohmann::json status)
{
    std::lock_guard lock(impl->mutex);
    impl->status = std::move(status);
}

} // namespace jellyfin
