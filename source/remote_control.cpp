// SPDX-License-Identifier: GPL-3.0-or-later
#include "remote_control.hpp"
#include "diagnostics.hpp"

#include <curl/curl.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#ifdef __SWITCH__
extern "C" {
#include <switch/kernel/random.h>
}
#endif

namespace jellyfin {
namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
constexpr std::size_t MaxMessage = 256 * 1024;
constexpr std::size_t MaxHeader = 16 * 1024;
using Curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

bool safeCredential(const std::string& text)
{
    return !text.empty() && text.size() <= 128 && std::ranges::all_of(text, [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

std::string base64(const unsigned char* data, std::size_t size)
{
    std::array<unsigned char, 128> output{};
    std::size_t written = 0;
    if (mbedtls_base64_encode(output.data(), output.size(), &written, data, size))
        throw Error("Remote encoding failed.");
    return {reinterpret_cast<char*>(output.data()), written};
}

std::string lower(std::string value)
{
    for (auto& c : value)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return value;
}

std::string trim(std::string value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    return begin == std::string::npos ? std::string{} :
        value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
}
}

struct RemoteControl::Impl {
    Session session;
    std::atomic<bool> stopped{false};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Json> pending;
    std::thread worker;

    void randomBytes(unsigned char* output, std::size_t size)
    {
#ifdef __SWITCH__
        randomGet(output, size);
#else
        std::random_device random;
        for (std::size_t i = 0; i < size; ++i) output[i] = static_cast<unsigned char>(random());
#endif
    }

    explicit Impl(Session value) : session(std::move(value))
    {
        session.server = serverUrl(session.server);
        if (!session.server.starts_with("https://") || !safeCredential(session.token) ||
            !safeCredential(session.deviceId))
            throw Error("Remote control requires a valid secure session.");
        worker = std::thread([this] { run(); });
    }

    ~Impl()
    {
        stopped = true;
        changed.notify_all();
        if (worker.joinable()) worker.join();
    }

    bool pause(std::chrono::milliseconds duration)
    {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, duration, [this] { return stopped.load(); });
        return !stopped;
    }

    static int cancel(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        return static_cast<Impl*>(self)->stopped ? 1 : 0;
    }

    Curl makeCurl(const std::string& url)
    {
        Curl curl(curl_easy_init(), curl_easy_cleanup);
        if (!curl) throw Error("Remote transport unavailable.");
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 5000L);
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl.get(), CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
        curl_easy_setopt(curl.get(), CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
#ifdef __SWITCH__
        curl_easy_setopt(curl.get(), CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem");
#endif
        curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, cancel);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, this);
        return curl;
    }

    std::string authorization() const
    {
        return "Authorization: MediaBrowser Client=\"Jellyfin NX\", Device=\"Nintendo Switch\", DeviceId=\"" +
            session.deviceId + "\", Version=\"0.1.0\", Token=\"" + session.token + "\"";
    }

    void capabilities()
    {
        auto curl = makeCurl(session.server + "/Sessions/Capabilities/Full");
        const auto auth = authorization();
        curl_slist* headers = curl_slist_append(nullptr, auth.c_str());
        if (!headers) throw Error("Remote headers unavailable.");
        std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> guard(headers, curl_slist_free_all);
        auto* appended = curl_slist_append(headers, "Content-Type: application/json");
        if (!appended) throw Error("Remote headers unavailable.");
        headers = appended;
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers);
        const std::string body = Json{{"PlayableMediaTypes", {"Video", "Audio"}},
            {"SupportedCommands", {"SetAudioStreamIndex", "SetSubtitleStreamIndex"}},
            {"SupportsMediaControl", true}, {"SupportsPersistentIdentifier", true}}.dump();
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION,
            +[](char*, std::size_t a, std::size_t b, void*) -> std::size_t { return a * b; });
        if (curl_easy_perform(curl.get()) != CURLE_OK) throw Error("Remote capabilities failed.");
        long status = 0;
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
        if (status != 204) throw Error("Remote capabilities rejected.");
    }

    void send(CURL* curl, const std::string& bytes)
    {
        std::size_t offset = 0;
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (offset < bytes.size() && !stopped) {
            std::size_t sent = 0;
            const auto code = curl_easy_send(curl, bytes.data() + offset, bytes.size() - offset, &sent);
            if (code != CURLE_OK && code != CURLE_AGAIN) throw Error("Remote send failed.");
            offset += sent;
            if (Clock::now() >= deadline) throw Error("Remote send timeout.");
            if (!sent) pause(std::chrono::milliseconds(10));
        }
        if (stopped) throw Error("Remote stopped.");
    }

    bool receive(CURL* curl, std::string& bytes)
    {
        std::array<char, 8192> buffer{};
        std::size_t received = 0;
        const auto code = curl_easy_recv(curl, buffer.data(), buffer.size(), &received);
        if (code == CURLE_AGAIN) return false;
        if (code != CURLE_OK || !received) throw Error("Remote disconnected.");
        if (bytes.size() + received > MaxMessage + MaxHeader)
            throw Error("Remote message too large.");
        bytes.append(buffer.data(), received);
        return true;
    }

    void frame(CURL* curl, unsigned char opcode, const std::string& payload)
    {
        if (payload.size() > MaxMessage) throw Error("Remote message too large.");
        std::string bytes;
        bytes.push_back(static_cast<char>(0x80 | opcode));
        if (payload.size() < 126) bytes.push_back(static_cast<char>(0x80 | payload.size()));
        else if (payload.size() <= 65535) {
            bytes.push_back(static_cast<char>(0x80 | 126));
            bytes.push_back(static_cast<char>(payload.size() >> 8));
            bytes.push_back(static_cast<char>(payload.size()));
        } else {
            bytes.push_back(static_cast<char>(0x80 | 127));
            const auto size = static_cast<std::uint64_t>(payload.size());
            for (int shift = 56; shift >= 0; shift -= 8)
                bytes.push_back(static_cast<char>(size >> shift));
        }
        std::array<unsigned char, 4> mask{};
        randomBytes(mask.data(), mask.size());
        for (auto c : mask) bytes.push_back(static_cast<char>(c));
        for (std::size_t i = 0; i < payload.size(); ++i)
            bytes.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % 4]));
        send(curl, bytes);
    }

    void connection()
    {
        const auto url = session.server + "/socket";
        const auto authorityBegin = url.find("://") + 3;
        const auto pathBegin = url.find('/', authorityBegin);
        const auto authority = url.substr(authorityBegin, pathBegin - authorityBegin);
        const auto path = url.substr(pathBegin);
        auto curl = makeCurl(url);
        curl_easy_setopt(curl.get(), CURLOPT_CONNECT_ONLY, 1L);
        if (curl_easy_perform(curl.get()) != CURLE_OK) throw Error("Remote connect failed.");
        std::array<unsigned char, 16> nonce{};
        randomBytes(nonce.data(), nonce.size());
        const auto key = base64(nonce.data(), nonce.size());
        const auto digestInput = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        std::array<unsigned char, 20> digest{};
        if (mbedtls_sha1_ret(reinterpret_cast<const unsigned char*>(digestInput.data()), digestInput.size(), digest.data()))
            throw Error("Remote handshake unavailable.");
        const auto accept = base64(digest.data(), digest.size());
        send(curl.get(), "GET " + path + " HTTP/1.1\r\nHost: " + authority + "\r\n" + authorization() +
            "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
            "\r\nSec-WebSocket-Version: 13\r\n\r\n");
        std::string bytes;
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        std::size_t headerEnd;
        while ((headerEnd = bytes.find("\r\n\r\n")) == std::string::npos) {
            if (stopped || Clock::now() >= deadline || bytes.size() > MaxHeader)
                throw Error("Remote upgrade timeout.");
            if (!receive(curl.get(), bytes)) pause(std::chrono::milliseconds(10));
        }
        if (headerEnd > MaxHeader || !bytes.starts_with("HTTP/1.1 101 "))
            throw Error("Remote upgrade rejected.");
        std::map<std::string, std::string> headers;
        for (auto begin = bytes.find("\r\n") + 2; begin < headerEnd;) {
            const auto end = bytes.find("\r\n", begin);
            const auto colon = bytes.find(':', begin);
            if (colon == std::string::npos || colon >= end) throw Error("Invalid remote headers.");
            headers[lower(trim(bytes.substr(begin, colon - begin)))] = trim(bytes.substr(colon + 1, end - colon - 1));
            begin = end + 2;
        }
        if (headers["sec-websocket-accept"] != accept || lower(headers["upgrade"]) != "websocket" ||
            lower(headers["connection"]).find("upgrade") == std::string::npos ||
            headers.contains("sec-websocket-extensions"))
            throw Error("Invalid remote handshake.");
        bytes.erase(0, headerEnd + 4);
        capabilities();
        diagnostics::log("remote", "connected");
        std::string fragment;
        bool fragmented = false;
        auto nextKeepAlive = Clock::now();
        auto lastReceived = Clock::now();
        auto keepAliveInterval = std::chrono::seconds(25);
        while (!stopped) {
            if (Clock::now() >= nextKeepAlive) {
                frame(curl.get(), 1, "{\"MessageType\":\"KeepAlive\"}");
                nextKeepAlive = Clock::now() + keepAliveInterval;
            }
            if (Clock::now() - lastReceived > std::chrono::seconds(90))
                throw Error("Remote keepalive expired.");
            bool consumed = false;
            while (bytes.size() >= 2) {
                const auto first = static_cast<unsigned char>(bytes[0]);
                const auto second = static_cast<unsigned char>(bytes[1]);
                const bool final = (first & 0x80) != 0;
                const auto opcode = first & 15;
                if ((first & 0x70) || (second & 0x80)) throw Error("Invalid remote frame.");
                std::uint64_t length = second & 127;
                std::size_t header = 2;
                if (length == 126) {
                    if (bytes.size() < 4) break;
                    length = (static_cast<unsigned char>(bytes[2]) << 8) | static_cast<unsigned char>(bytes[3]);
                    header = 4;
                    if (length < 126) throw Error("Invalid remote frame length.");
                } else if (length == 127) {
                    if (bytes.size() < 10) break;
                    length = 0;
                    for (int i = 2; i < 10; ++i) length = (length << 8) | static_cast<unsigned char>(bytes[i]);
                    header = 10;
                    if (length < 65536) throw Error("Invalid remote frame length.");
                }
                if (length > MaxMessage || (opcode >= 8 && (!final || length > 125)))
                    throw Error("Invalid remote frame size.");
                if (bytes.size() < header + length) break;
                auto payload = bytes.substr(header, static_cast<std::size_t>(length));
                bytes.erase(0, header + static_cast<std::size_t>(length));
                consumed = true;
                lastReceived = Clock::now();
                if (opcode == 8) {
                    if (payload.size() == 1) throw Error("Invalid remote close frame.");
                    frame(curl.get(), 8, payload);
                    return;
                }
                if (opcode == 9) { frame(curl.get(), 10, payload); continue; }
                if (opcode == 10) continue;
                if (opcode == 1) {
                    if (fragmented) throw Error("Invalid remote fragment.");
                    fragment = std::move(payload);
                    fragmented = !final;
                } else if (opcode == 0 && fragmented) {
                    if (fragment.size() + payload.size() > MaxMessage) throw Error("Remote message too large.");
                    fragment += payload;
                    fragmented = !final;
                } else throw Error("Unsupported remote frame.");
                if (fragmented) continue;
                auto message = Json::parse(fragment, nullptr, false);
                fragment.clear();
                if (!message.is_object() || !message.contains("MessageType") || !message["MessageType"].is_string())
                    continue;
                const auto type = message["MessageType"].get<std::string>();
                if (type == "ForceKeepAlive") {
                    if (message.contains("Data") && message["Data"].is_number_integer() &&
                        message["Data"] >= 2 && message["Data"] <= 3600)
                        keepAliveInterval = std::chrono::seconds(message["Data"].get<int>() / 2);
                    frame(curl.get(), 1, "{\"MessageType\":\"KeepAlive\"}");
                    nextKeepAlive = Clock::now() + keepAliveInterval;
                } else if (type == "Play" || type == "Playstate" || type == "GeneralCommand") {
                    std::lock_guard lock(mutex);
                    if (pending.size() >= 64) throw Error("Remote command queue full.");
                    pending.push_back(std::move(message));
                }
            }
            if (!receive(curl.get(), bytes) && !consumed) pause(std::chrono::milliseconds(20));
        }
    }

    void run() noexcept
    {
        unsigned backoff = 1;
        while (!stopped) {
            const auto began = Clock::now();
            try { connection(); }
            catch (...) { if (!stopped) diagnostics::log("remote", "disconnected"); }
            if (Clock::now() - began > std::chrono::seconds(60)) backoff = 1;
            if (!pause(std::chrono::seconds(backoff))) break;
            backoff = std::min(backoff * 2, 30U);
        }
    }
};

RemoteControl::RemoteControl(Session session) : impl(std::make_unique<Impl>(std::move(session))) {}
RemoteControl::~RemoteControl() = default;

std::vector<nlohmann::json> RemoteControl::poll()
{
    std::lock_guard lock(impl->mutex);
    std::vector<Json> result;
    result.reserve(impl->pending.size());
    while (!impl->pending.empty()) {
        result.push_back(std::move(impl->pending.front()));
        impl->pending.pop_front();
    }
    return result;
}

} // namespace jellyfin
