// SPDX-License-Identifier: GPL-3.0-or-later
#include "update.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#ifdef __SWITCH__
#include <mbedtls/sha256.h>
#else
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unistd.h>

namespace update {
namespace {

using Json = nlohmann::json;

constexpr auto RepoApi = "https://api.github.com/repos/marmota94/jellyfin_nx/releases";
constexpr auto StagedPath = "sdmc:/switch/jellyfin_nx/jellyfin_nx.nro.update";
constexpr auto BackupPath = "sdmc:/switch/jellyfin_nx/jellyfin_nx.nro.bak";
constexpr std::uint64_t MaxAsset = 128 * 1024 * 1024;
std::mutex updateFiles;

std::optional<std::array<unsigned, 3>> parseVersion(std::string_view text)
{
    if (text.starts_with('v'))
        text.remove_prefix(1);
    std::array<unsigned, 3> parts{};
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto dot = text.find('.');
        const bool final = i + 1 == parts.size();
        if ((dot == text.npos) != final)
            return {};
        const auto part = text.substr(0, dot);
        if (part.empty() || (part.size() > 1 && part.starts_with('0')))
            return {};
        const auto result = std::from_chars(part.data(), part.data() + part.size(), parts[i]);
        if (result.ec != std::errc{} || result.ptr != part.data() + part.size())
            return {};
        if (!final)
            text.remove_prefix(dot + 1);
    }
    return parts;
}

bool validRelease(const Release& release)
{
    return parseVersion(release.version).has_value() && release.assetId && release.size >= 184 &&
        release.size <= MaxAsset && release.digest.size() == 71 && release.digest.starts_with("sha256:") &&
        std::ranges::all_of(std::string_view(release.digest).substr(7), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
}

std::string jsonText(const Json& object, const char* key)
{
    const auto value = object.find(key);
    return value != object.end() && value->is_string() ? value->get<std::string>() : std::string{};
}

std::uint64_t jsonUint(const Json& object, const char* key)
{
    const auto value = object.find(key);
    return value != object.end() && value->is_number_unsigned() ? value->get<std::uint64_t>() : 0;
}

std::optional<Release> readRelease(std::string_view body, std::string_view current)
{
    const auto currentParts = parseVersion(current);
    if (!currentParts)
        throw std::runtime_error("The installed version is not a stable release.");
    const auto doc = Json::parse(body, nullptr, false);
    if (!doc.is_object())
        throw std::runtime_error("GitHub returned invalid release information.");
    const auto draft = doc.find("draft");
    const auto prerelease = doc.find("prerelease");
    if (draft == doc.end() || prerelease == doc.end() || *draft != false || *prerelease != false)
        return {};
    const auto tag = jsonText(doc, "tag_name");
    const auto parts = parseVersion(tag);
    if (!parts || *parts <= *currentParts)
        return {};
    const auto assets = doc.find("assets");
    if (assets != doc.end() && assets->is_array()) {
        for (const auto& asset : *assets) {
            if (!asset.is_object() || jsonText(asset, "name") != "jellyfin_nx.nro" ||
                jsonText(asset, "state") != "uploaded")
                continue;
            Release release{tag, jsonUint(asset, "id"), jsonUint(asset, "size"), jsonText(asset, "digest")};
            if (validRelease(release))
                return release;
        }
    }
    throw std::runtime_error("The GitHub release has no verified Jellyfin NX binary.");
}

struct Sink {
    std::size_t limit;
    std::size_t bytes = 0;
    int fd = -1;
    std::string body{};
    long status = 0;
};

std::size_t readHeader(char* data, std::size_t size, std::size_t count, void* userdata) noexcept
{
    const std::string_view header(data, size * count);
    if (header.starts_with("HTTP/")) {
        auto& sink = *static_cast<Sink*>(userdata);
        sink.status = 0;
        const auto space = header.find(' ');
        if (space != header.npos)
            std::from_chars(header.data() + space + 1, header.data() + header.size(), sink.status);
    }
    return header.size();
}

std::size_t writeResponse(char* data, std::size_t size, std::size_t count, void* userdata) noexcept
{
    auto& sink = *static_cast<Sink*>(userdata);
    if (sink.status != 200)
        return size * count;
    if (size && count > (sink.limit - sink.bytes) / size)
        return 0;
    const auto bytes = size * count;
    try {
        if (sink.fd >= 0) {
            std::size_t written = 0;
            while (written < bytes) {
                const auto result = ::write(sink.fd, data + written, bytes - written);
                if (result < 0 && errno == EINTR)
                    continue;
                if (result <= 0)
                    return 0;
                written += static_cast<std::size_t>(result);
            }
        } else {
            sink.body.append(data, bytes);
        }
        sink.bytes += bytes;
        return bytes;
    } catch (...) {
        return 0;
    }
}

struct Response {
    long status;
    std::string redirect;
};

Response request(const std::string& url, std::string_view token, bool binary, Sink& sink)
{
    if (token.size() > 512 || !std::ranges::all_of(token, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    }))
        throw std::runtime_error("Use a valid GitHub access token.");

    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        throw std::runtime_error("Could not initialize the update connection.");

    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    const auto append = [&headers](const std::string& header) {
        auto* list = curl_slist_append(headers.get(), header.c_str());
        if (!list)
            throw std::runtime_error("Could not prepare the GitHub request.");
        headers.release();
        headers.reset(list);
    };
    append(binary ? "Accept: application/octet-stream" : "Accept: application/vnd.github+json");
    if (!token.empty())
        append("Authorization: Bearer " + std::string(token));

    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "Jellyfin-NX-Updater");
    curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 6000L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, binary ? 180000L : 15000L);
    curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(curl.get(), CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, readHeader);
    curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &sink);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, writeResponse);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &sink);

    if (curl_easy_perform(curl.get()) != CURLE_OK)
        throw std::runtime_error("Could not receive the update from GitHub.");
    Response response{};
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &response.status);
    char* redirect = nullptr;
    if (response.status == 302 && curl_easy_getinfo(curl.get(), CURLINFO_REDIRECT_URL, &redirect) == CURLE_OK && redirect)
        response.redirect = redirect;
    return response;
}

void checkHttp(long status)
{
    if (status == 200)
        return;
    if (status == 401 || status == 404)
        throw std::runtime_error("GitHub release unavailable. A private release needs a GitHub Contents read token.");
    throw std::runtime_error("GitHub could not return the release (HTTP " + std::to_string(status) + ").");
}

std::uint64_t littleEndian(const unsigned char* bytes, int size)
{
    std::uint64_t value = 0;
    for (int i = size - 1; i >= 0; --i)
        value = (value << 8) | bytes[i];
    return value;
}

bool validNro(const char* path, std::uint64_t expectedSize = 0)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    if (!file || length < 184)
        return false;
    const auto size = static_cast<std::uint64_t>(length);
    if (size > MaxAsset || (expectedSize && size != expectedSize))
        return false;

    std::array<unsigned char, 128> header{};
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(header.data()), header.size()) || littleEndian(header.data() + 16, 4) != 0x304f524e)
        return false;
    const auto executable = littleEndian(header.data() + 24, 4);
    if (executable < header.size() || size - 56 < executable)
        return false;
    std::uint64_t segmentEnd = 0;
    for (auto offset : {32, 40, 48}) {
        const auto start = littleEndian(header.data() + offset, 4);
        const auto length = littleEndian(header.data() + offset + 4, 4);
        if (start < segmentEnd || start + length > executable)
            return false;
        segmentEnd = start + length;
    }

    std::array<unsigned char, 56> assets{};
    file.seekg(executable);
    if (!file.read(reinterpret_cast<char*>(assets.data()), assets.size()) || littleEndian(assets.data(), 4) != 0x54455341 ||
        littleEndian(assets.data() + 4, 4) != 0)
        return false;
    const auto extent = size - executable;
    const auto nacpOffset = littleEndian(assets.data() + 24, 8);
    const auto nacpSize = littleEndian(assets.data() + 32, 8);
    const auto romfsOffset = littleEndian(assets.data() + 40, 8);
    const auto romfsSize = littleEndian(assets.data() + 48, 8);
    if (nacpOffset < assets.size() || nacpOffset > extent || nacpSize != 0x4000 ||
        nacpSize > extent - nacpOffset || romfsOffset < nacpOffset + nacpSize ||
        romfsOffset > extent || romfsSize == 0 || romfsSize > extent - romfsOffset)
        return false;

    constexpr char expectedTitle[] = "Jellyfin NX";
    std::array<char, sizeof(expectedTitle)> name{};
    file.seekg(executable + nacpOffset);
    return file.read(name.data(), name.size()) &&
        std::equal(name.begin(), name.end(), expectedTitle);
}

bool validDigest(const char* path, std::string_view expected)
{
    std::ifstream file(path, std::ios::binary);
    std::array<unsigned char, 32> output{};
    const auto readChunks = [&](auto hash) {
        std::array<unsigned char, 16 * 1024> buffer{};
        while (file) {
            file.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
            if (file.gcount() != 0 && !hash(buffer.data(), static_cast<std::size_t>(file.gcount())))
                return false;
        }
        return file.eof() && !file.bad();
    };
#ifdef __SWITCH__
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    const bool valid = mbedtls_sha256_starts_ret(&context, 0) == 0 &&
        readChunks([&context](const auto* data, auto size) { return mbedtls_sha256_update_ret(&context, data, size) == 0; }) &&
        mbedtls_sha256_finish_ret(&context, output.data()) == 0;
    mbedtls_sha256_free(&context);
#else
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const bool valid = context && EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) == 1 &&
        readChunks([&context](const auto* data, auto size) { return EVP_DigestUpdate(context.get(), data, size) == 1; }) &&
        EVP_DigestFinal_ex(context.get(), output.data(), nullptr) == 1;
#endif
    if (!valid)
        return false;
    constexpr char hex[] = "0123456789abcdef";
    std::string digest = "sha256:";
    for (unsigned char byte : output) {
        digest += hex[byte >> 4];
        digest += hex[byte & 15];
    }
    return digest == expected;
}

void verifyStaged(const Release& release)
{
    if (!validRelease(release) || !validNro(StagedPath, release.size) || !validDigest(StagedPath, release.digest))
        throw std::runtime_error("The downloaded update failed NRO or SHA-256 verification.");
}

} // namespace

std::optional<Release> check(std::string_view currentVersion, std::string_view token)
{
    Sink sink{1024 * 1024};
    const auto result = request(std::string(RepoApi) + "/latest", token, false, sink);
    checkHttp(result.status);
    return readRelease(sink.body, currentVersion);
}

void stage(const Release& release, std::string_view token)
{
    std::lock_guard lock(updateFiles);
    if (!validRelease(release) || !validNro(InstallPath.data()))
        throw std::runtime_error("Install Jellyfin NX in /switch/jellyfin_nx/ before updating.");
    if (unlink(StagedPath) != 0 && errno != ENOENT)
        throw std::runtime_error("Could not prepare the update on the SD card.");
    int fd = open(StagedPath, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0)
        throw std::runtime_error("Could not open the update file on the SD card.");

    try {
        Sink sink{release.size, 0, fd};
        auto response = request(std::string(RepoApi) + "/assets/" + std::to_string(release.assetId), token, true, sink);
        if (response.status == 302) {
            if (!response.redirect.starts_with("https://release-assets.githubusercontent.com/") &&
                !response.redirect.starts_with("https://objects.githubusercontent.com/"))
                throw std::runtime_error("GitHub sent the update to an unexpected host.");
            // The signed asset URL needs no repository token.
            response = request(response.redirect, {}, true, sink);
        }
        checkHttp(response.status);
        if (fsync(fd) != 0)
            throw std::runtime_error("Could not write the update to the SD card.");
        const auto closed = close(fd);
        fd = -1;
        if (closed != 0)
            throw std::runtime_error("Could not write the update to the SD card.");
        verifyStaged(release);
    } catch (...) {
        if (fd >= 0)
            close(fd);
        unlink(StagedPath);
        throw;
    }
}

void installStaged(const Release& release, std::string_view launchPath)
{
    std::lock_guard lock(updateFiles);
    if (launchPath != InstallPath || !validNro(InstallPath.data()))
        throw std::runtime_error("Launch Jellyfin NX from /switch/jellyfin_nx/ before updating.");
    verifyStaged(release);
    if (unlink(BackupPath) != 0 && errno != ENOENT)
        throw std::runtime_error("Could not prepare the update backup on the SD card.");
    if (rename(InstallPath.data(), BackupPath) != 0)
        throw std::runtime_error("Could not back up Jellyfin NX before updating.");
    if (rename(StagedPath, InstallPath.data()) != 0) {
        if (rename(BackupPath, InstallPath.data()) != 0)
            throw std::runtime_error("Could not install the update. Restore jellyfin_nx.nro.bak on the SD card.");
        throw std::runtime_error("Could not install the update. The previous app was restored.");
    }
}

} // namespace update
