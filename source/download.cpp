// SPDX-License-Identifier: GPL-3.0-or-later
#include "download.hpp"
#include "diagnostics.hpp"
#include "jellyfin.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string_view>
#include <system_error>
#include <vector>
#include <unistd.h>

namespace jellyfin {
namespace {

constexpr char DownloadDirectory[] = "sdmc:/switch/jellyfin_nx/downloads";
constexpr char PartialPrefix[] = ".download-";
constexpr char PartialSuffix[] = ".part";
constexpr std::string_view MediaExtensions =
    "|3gp|aac|ac3|aif|aiff|alac|ape|asf|avi|eac3|flac|flv|m2ts|m4a|m4b|m4v|"
    "mka|mkv|mov|mp2|mp3|mp4|mpeg|mpg|mts|oga|ogg|ogv|opus|rm|rmvb|ts|"
    "vob|wav|webm|wma|wmv|wv|";
namespace fs = std::filesystem;
constexpr size_t WriteBatch = 2 * 1024 * 1024;

bool asciiLetterOrDigit(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool partialDownload(std::string_view name)
{
    if (!name.starts_with(PartialPrefix) || !name.ends_with(PartialSuffix))
        return false;
    name.remove_prefix(sizeof(PartialPrefix) - 1);
    name.remove_suffix(sizeof(PartialSuffix) - 1);
    if (name.size() == 6 && std::ranges::all_of(name, asciiLetterOrDigit))
        return true;
    // Before mkstemps, temporary names used a decimal counter.
    unsigned counter;
    if (name.empty() || (name.size() > 1 && name.front() == '0'))
        return false;
    const auto end = name.data() + name.size();
    const auto parsed = std::from_chars(name.data(), end, counter);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool safeId(std::string_view value)
{
    return !value.empty() && value.size() <= 128 && value != "." && value != ".." &&
        std::ranges::all_of(value, [](unsigned char c) {
            return asciiLetterOrDigit(c) || c == '-' || c == '_' || c == '.';
        });
}

bool fileTitleCharacter(unsigned char c)
{
    return asciiLetterOrDigit(c) || c == ' ' || c == '.' || c == '_' || c == '-' || c == '(' || c == ')';
}

char lowerAscii(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool completedDownload(std::string_view name)
{
    if (name.empty() || name.front() == '.' || name.size() > 246)
        return false;
    const auto dot = name.rfind('.');
    if (dot == name.npos)
        return false;
    const auto suffix = name.substr(dot + 1);
    if (suffix.empty() || suffix.size() > 8 || !std::ranges::all_of(suffix, asciiLetterOrDigit))
        return false;
    auto extension = std::string(suffix);
    std::ranges::transform(extension, extension.begin(), lowerAscii);
    if (extension != "bin" && MediaExtensions.find("|" + extension + "|") == MediaExtensions.npos)
        return false;
    name = name.substr(0, dot);
    if (name.ends_with(" [1080p]"))
        name.remove_suffix(8);
    else if (name.ends_with(" [720p]"))
        name.remove_suffix(7);
    const auto idStart = name.rfind(" [");
    return idStart != name.npos && idStart > 0 && idStart <= 96 && name.ends_with(']') &&
        std::ranges::all_of(name.substr(0, idStart), fileTitleCharacter) &&
        safeId(name.substr(idStart + 2, name.size() - idStart - 3));
}

bool startsWith(std::string_view value, std::string_view prefix)
{
    return value.size() >= prefix.size() &&
        std::equal(prefix.begin(), prefix.end(), value.begin(),
                   [](char a, char b) { return a == lowerAscii(b); });
}

std::string_view trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    return first == value.npos ? std::string_view{} :
        value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

std::string extensionFrom(std::string_view disposition, std::string_view mime)
{
    for (auto split = disposition.find(';'); split != disposition.npos; split = disposition.find(';')) {
        disposition = trim(disposition.substr(split + 1));
        const bool encoded = startsWith(disposition, "filename*=");
        if (!encoded && !startsWith(disposition, "filename="))
            continue;
        auto name = trim(disposition.substr(encoded ? 10 : 9));
        if (name.starts_with('"')) {
            name.remove_prefix(1);
            name = name.substr(0, name.find('"'));
        } else {
            name = trim(name.substr(0, name.find(';')));
        }
        const auto dot = name.rfind('.');
        if (dot == name.npos)
            continue;
        const auto ext = name.substr(dot + 1);
        if (ext.empty() || ext.size() > 8 || !std::ranges::all_of(ext, asciiLetterOrDigit))
            continue;
        auto normalized = std::string(ext);
        std::ranges::transform(normalized, normalized.begin(), lowerAscii);
        if (MediaExtensions.find("|" + normalized + "|") != MediaExtensions.npos)
            return "." + normalized;
    }

    constexpr std::pair<std::string_view, std::string_view> known[] = {
        {"video/mp4", ".mp4"}, {"video/x-matroska", ".mkv"}, {"video/webm", ".webm"},
        {"video/x-msvideo", ".avi"}, {"video/quicktime", ".mov"}, {"video/mp2t", ".ts"},
        {"audio/mpeg", ".mp3"}, {"audio/flac", ".flac"}, {"audio/mp4", ".m4a"},
        {"audio/aac", ".aac"}, {"audio/ogg", ".ogg"}, {"audio/wav", ".wav"},
    };
    mime = trim(mime.substr(0, mime.find(';')));
    for (const auto& [type, suffix] : known)
        if (mime.size() == type.size() && startsWith(mime, type))
            return std::string(suffix);
    return ".bin";
}

std::string destination(const Item& item, const std::string& suffix)
{
    std::string name;
    for (unsigned char c : item.name) {
        if (name.size() == 96)
            break;
        name += fileTitleCharacter(c) ? static_cast<char>(c) : '_';
    }
    const auto first = name.find_first_not_of(" ._");
    const auto last = name.find_last_not_of(" ._");
    name = first == name.npos ? "Media" : name.substr(first, last - first + 1);

    return std::string(DownloadDirectory) + "/" + name + " [" + item.id + "]" + suffix;
}

const char* diskError(int failure)
{
    diagnostics::log("download", "sd_write_failed", failure);
    if (failure == ENOSPC)
        return "There is not enough free space on the SD card.";
    if (failure == EFBIG)
        return "The media file is too large for this SD card filesystem.";
    return "Could not write the download to the SD card.";
}

struct TemporaryFile {
    std::string path;
    int fd = -1;
    bool created = false;

    ~TemporaryFile()
    {
        if (fd >= 0)
            ::close(fd);
        if (created)
            ::unlink(path.c_str());
    }
};

struct Transfer {
    DownloadProgress& progress;
    int fd;
    int diskFailure = 0;
    long status = 0;
    std::string disposition;
    std::string mime;
    bool expectMp4 = false;
    // Horizon's SD driver is slow with curl-sized writes; batch them.
    std::vector<char> pending = std::vector<char>(WriteBatch);
    size_t pendingSize = 0;

    bool flush() noexcept
    {
        size_t written = 0;
        while (written < pendingSize) {
            const auto result = ::write(fd, pending.data() + written, pendingSize - written);
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0) {
                diskFailure = result < 0 ? errno : EIO;
                return false;
            }
            written += static_cast<size_t>(result);
        }
        pendingSize = 0;
        return true;
    }

    bool isMedia() const
    {
        if (expectMp4) {
            const auto type = trim(std::string_view(mime).substr(0, mime.find(';')));
            return type.size() == 9 && startsWith(type, "video/mp4");
        }
        return !startsWith(mime, "text/html") && !startsWith(mime, "application/json") &&
               (startsWith(trim(disposition), "attachment") ||
                startsWith(mime, "video/") || startsWith(mime, "audio/"));
    }
};

size_t readHeader(char* buffer, size_t size, size_t count, void* context) noexcept
{
    const auto length = size * count;
    auto& transfer = *static_cast<Transfer*>(context);
    auto line = std::string_view(buffer, length);
    try {
        if (line.starts_with("HTTP/")) {
            transfer.status = 0;
            transfer.disposition.clear();
            transfer.mime.clear();
            const auto space = line.find(' ');
            if (space != line.npos)
                std::from_chars(line.data() + space + 1, line.data() + line.size(), transfer.status);
        } else if (line.size() <= 4096) {
            if (startsWith(line, "content-disposition:"))
                transfer.disposition = trim(line.substr(20));
            else if (startsWith(line, "content-type:"))
                transfer.mime = trim(line.substr(13));
        }
    } catch (...) {
        return 0;
    }
    return length;
}

size_t writeMedia(char* buffer, size_t size, size_t count, void* context) noexcept
{
    const auto length = size * count;
    auto& transfer = *static_cast<Transfer*>(context);
    if (transfer.status != 200 || !transfer.isMedia())
        return 0;

    if (transfer.progress.cancelled.load())
        return 0;
    size_t copied = 0;
    while (copied < length) {
        const auto bytes = std::min(length - copied, transfer.pending.size() - transfer.pendingSize);
        std::memcpy(transfer.pending.data() + transfer.pendingSize, buffer + copied, bytes);
        transfer.pendingSize += bytes;
        copied += bytes;
        if (transfer.pendingSize == transfer.pending.size() && !transfer.flush())
            return 0;
    }
    transfer.progress.received.fetch_add(static_cast<std::uint64_t>(length));
    return length;
}

int updateProgress(void* context, curl_off_t total, curl_off_t, curl_off_t, curl_off_t) noexcept
{
    auto& progress = *static_cast<DownloadProgress*>(context);
    if (total > 0)
        progress.total.store(static_cast<std::uint64_t>(total));
    return progress.cancelled.load() ? 1 : 0;
}

size_t discardProbe(char*, size_t, size_t, void*) noexcept
{
    return 0;
}

void checkStatus(long status, bool allowRange = false)
{
    if (status != 0 && status != 200 && !(allowRange && status == 206)) {
        diagnostics::log("download", "http_failed", status);
        Error error("Jellyfin returned HTTP " + std::to_string(status) + " for the download.");
        error.status = status;
        throw error;
    }
}

} // namespace

void cleanPartialDownloads()
{
    std::error_code error;
    if (!fs::is_directory(fs::symlink_status(DownloadDirectory, error)))
        return;
    for (fs::directory_iterator entry(DownloadDirectory, error), end; !error && entry != end; entry.increment(error)) {
        if (!partialDownload(entry->path().filename().string()))
            continue;
        std::error_code fileError;
        if (fs::is_regular_file(entry->symlink_status(fileError)) && ::unlink(entry->path().c_str()) != 0 && errno != ENOENT)
            diagnostics::log("download", "partial_cleanup_failed", errno);
    }
    if (error)
        diagnostics::log("download", "partial_scan_failed", error.value());
}

std::vector<DownloadFile> downloadedFiles()
{
    std::vector<DownloadFile> files;
    std::error_code error;
    const auto folder = fs::symlink_status(DownloadDirectory, error);
    if (error == std::errc::no_such_file_or_directory || folder.type() == fs::file_type::not_found)
        return files;
    if (error || !fs::is_directory(folder))
        throw Error("Could not read the downloads folder on the SD card.");
    for (fs::directory_iterator entry(DownloadDirectory, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = entry->path().filename().string();
        if (!completedDownload(name))
            continue;
        std::error_code fileError;
        if (!fs::is_regular_file(entry->symlink_status(fileError)) || fileError)
            continue;
        const auto size = entry->file_size(fileError);
        if (!fileError)
            files.push_back({name, size});
    }
    if (error)
        throw Error("Could not read the downloads folder on the SD card.");
    std::ranges::sort(files, {}, &DownloadFile::name);
    return files;
}

DownloadStorage downloadStorage()
{
    DownloadStorage usage;
    std::error_code error;
#if defined(__SWITCH__) && !defined(__linux__)
    const auto space = fs::space("sdmc:/", error);
#else
    const auto space = fs::space(fs::exists("sdmc:/", error) ? "sdmc:/" : ".", error);
#endif
    if (!error) {
        usage.capacity = space.capacity;
        usage.available = space.available;
    }
    for (const auto& file : downloadedFiles())
        usage.downloaded += file.size;
    return usage;
}

std::string downloadedPath(const std::string& name)
{
    const auto files = downloadedFiles();
    if (std::ranges::find(files, name, &DownloadFile::name) == files.end())
        throw Error("Choose a completed download to play.");
    return std::string(DownloadDirectory) + "/" + name;
}

void deleteDownload(const std::string& name)
{
    if (!completedDownload(name))
        throw Error("Choose a completed download to delete.");
    std::error_code error;
    const auto folder = fs::symlink_status(DownloadDirectory, error);
    if (error == std::errc::no_such_file_or_directory || folder.type() == fs::file_type::not_found)
        return;
    if (error || !fs::is_directory(folder))
        throw Error("Could not read the downloads folder on the SD card.");
    const auto path = std::string(DownloadDirectory) + "/" + name;
    const auto file = fs::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory || file.type() == fs::file_type::not_found)
        return;
    if (error || !fs::is_regular_file(file) || (::unlink(path.c_str()) != 0 && errno != ENOENT))
        throw Error("Could not delete the download from the SD card.");
}

std::string download(const Session& session, const Item& item, DownloadProgress& progress, DownloadQuality quality)
{
    if (item.folder || !safeId(item.id) || (quality != DownloadQuality::Original && item.type == "Audio"))
        throw Error("Choose an individual media file to download.");
    if (!safeId(session.token) || !safeId(session.deviceId))
        throw Error("Sign in before downloading media.");
    const auto base = serverUrl(session.server);
    if (!base.starts_with("https://"))
        throw Error("Downloads require an HTTPS Jellyfin connection.");
    if (progress.cancelled.load())
        throw Error("Download cancelled.");
    const long maximumHeight = quality == DownloadQuality::Original ? 0 :
        quality == DownloadQuality::HD1080 ? 1080 : 720;
    diagnostics::log("download", "started", maximumHeight);
    progress.received.store(0);
    progress.total.store(0);

    std::error_code directoryError;
    std::filesystem::create_directories(DownloadDirectory, directoryError);
    if (directoryError) {
        diagnostics::log("download", "sd_directory_failed", directoryError.value());
        throw Error("Could not create the downloads folder on the SD card.");
    }

    TemporaryFile temporary{std::string(DownloadDirectory) + "/" + PartialPrefix + "XXXXXX" + PartialSuffix};
    temporary.fd = ::mkstemps(temporary.path.data(), sizeof(PartialSuffix) - 1);
    const int fd = temporary.fd;
    if (fd < 0)
        throw Error(diskError(errno));
    temporary.created = true;

    const std::string originalUrl = base + "/Items/" + item.id + "/Download";
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        throw Error("Could not initialize the download.");

    const std::string authorization = "Authorization: MediaBrowser Client=\"Jellyfin NX\", "
        "Device=\"Nintendo Switch\", DeviceId=\"" + session.deviceId +
        "\", Version=\"0.1.0\", Token=\"" + session.token + "\"";
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, authorization.c_str()), curl_slist_free_all);
    if (!headers)
        throw Error("Could not prepare the download.");

    Transfer transfer{progress, fd, 0, 0, {}, {}};
    curl_easy_setopt(curl.get(), CURLOPT_URL, originalUrl.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(curl.get(), CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
#ifdef __SWITCH__
    curl_easy_setopt(curl.get(), CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem");
#endif
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_BUFFERSIZE, 512L * 1024);
    curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, readHeader);
    curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &transfer);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &transfer);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, updateProgress);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &progress);

    std::string qualitySuffix;
    std::string videoUrl;
    if (quality != DownloadQuality::Original) {
        // Check the item's download permission before requesting a playback transcode.
        curl_easy_setopt(curl.get(), CURLOPT_RANGE, "0-0");
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, discardProbe);
        const auto probe = curl_easy_perform(curl.get());
        if (progress.cancelled.load()) {
            diagnostics::log("download", "cancelled");
            throw Error("Download cancelled.");
        }
        checkStatus(transfer.status, true);
        if (transfer.status != 200 && transfer.status != 206) {
            diagnostics::log("download", "probe_curl_failed", static_cast<long>(probe));
            throw Error(std::string("Download failed: ") + curl_easy_strerror(probe));
        }
        if (!transfer.isMedia()) {
            diagnostics::log("download", "probe_invalid_media");
            throw Error("Jellyfin did not return a media file.");
        }
        if (probe != CURLE_OK && probe != CURLE_WRITE_ERROR) {
            diagnostics::log("download", "probe_curl_failed", static_cast<long>(probe));
            throw Error(std::string("Download failed: ") + curl_easy_strerror(probe));
        }

        const bool fullHd = quality == DownloadQuality::HD1080;
        qualitySuffix = fullHd ? " [1080p].mp4" : " [720p].mp4";
        videoUrl = base + "/Videos/" + item.id + "/stream.mp4"
            "?VideoCodec=h264&AudioCodec=aac&EnableAutoStreamCopy=false&AllowVideoStreamCopy=false"
            "&AllowAudioStreamCopy=false&MaxWidth=" +
            (fullHd ? "1920&MaxHeight=1080&VideoBitRate=6000000" : "1280&MaxHeight=720&VideoBitRate=3000000");
        progress.total.store(0);
        transfer.status = 0;
        transfer.disposition.clear();
        transfer.mime.clear();
        transfer.expectMp4 = true;
        curl_easy_setopt(curl.get(), CURLOPT_RANGE, nullptr);
        curl_easy_setopt(curl.get(), CURLOPT_URL, videoUrl.c_str());
    }
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, writeMedia);
    const auto result = curl_easy_perform(curl.get());
    if (progress.cancelled.load()) {
        diagnostics::log("download", "cancelled");
        throw Error("Download cancelled.");
    }
    checkStatus(transfer.status);
    if (result == CURLE_OK && !transfer.diskFailure)
        transfer.flush();
    if (transfer.diskFailure)
        throw Error(diskError(transfer.diskFailure));
    if (transfer.status == 200 && !transfer.isMedia()) {
        diagnostics::log("download", "invalid_media");
        throw Error("Jellyfin did not return a media file.");
    }
    if (result != CURLE_OK) {
        diagnostics::log("download", "curl_failed", static_cast<long>(result));
        throw Error(std::string("Download failed: ") + curl_easy_strerror(result));
    }
    if (transfer.status != 200 || progress.received.load() == 0) {
        diagnostics::log("download", "empty_response");
        throw Error("Jellyfin returned an empty download.");
    }

    const auto total = progress.total.load();
    if (total && progress.received.load() != total) {
        diagnostics::log("download", "incomplete_response");
        throw Error("The full media file did not arrive.");
    }
    if (::fsync(fd) != 0)
        throw Error(diskError(errno));
    temporary.fd = -1;
    if (::close(fd) != 0)
        throw Error(diskError(errno));
    if (progress.cancelled.load())
        throw Error("Download cancelled.");

    const auto finalPath = destination(item, qualitySuffix.empty() ?
        extensionFrom(transfer.disposition, transfer.mime) : qualitySuffix);
#if defined(__SWITCH__) && !defined(__linux__)
    // Horizon's SD rename fails when the destination exists.
    const int published = std::rename(temporary.path.c_str(), finalPath.c_str());
    if (published == 0)
        temporary.created = false;
#else
    const int published = ::link(temporary.path.c_str(), finalPath.c_str());
#endif
    if (published != 0)
        throw Error(errno == EEXIST ? "This media file is already downloaded." : diskError(errno));
    diagnostics::log("download", "completed");
    return finalPath;
}

} // namespace jellyfin
