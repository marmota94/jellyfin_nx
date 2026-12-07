// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace jellyfin {

struct Session;
struct Item;

struct DownloadProgress {
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> total{0};
    std::atomic<bool> cancelled{false};
};

enum class DownloadQuality { Original, HD1080, HD720 };

struct DownloadStorage {
    std::uint64_t downloaded = 0;
    std::uint64_t capacity = 0;
    std::uint64_t available = 0;
};

struct DownloadFile {
    std::string name;
    std::uint64_t size;
};

std::string download(const Session& session, const Item& item, DownloadProgress& progress,
                     DownloadQuality quality = DownloadQuality::Original);
DownloadStorage downloadStorage();
std::vector<DownloadFile> downloadedFiles();
std::string downloadedPath(const std::string& name);
void deleteDownload(const std::string& name);
void cleanPartialDownloads();

} // namespace jellyfin
