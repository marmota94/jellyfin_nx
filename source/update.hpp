// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace update {

inline constexpr std::string_view InstallPath = "sdmc:/switch/jellyfin_nx/jellyfin_nx.nro";

struct Release {
    std::string version;
    std::uint64_t assetId = 0;
    std::uint64_t size = 0;
    std::string digest;
};

std::optional<Release> check(std::string_view currentVersion, std::string_view token = {});
void stage(const Release& release, std::string_view token = {});
// Call after the app is done reading the running NRO's RomFS.
void installStaged(const Release& release, std::string_view launchPath);

} // namespace update
