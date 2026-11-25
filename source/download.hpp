// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace jellyfin {

struct Session;
struct Item;

struct DownloadProgress {
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> total{0};
    std::atomic<bool> cancelled{false};
};

std::string download(const Session& session, const Item& item, DownloadProgress& progress);

} // namespace jellyfin
