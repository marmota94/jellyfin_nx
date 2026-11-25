// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aurore/core/i18n.hpp>
#include <string>
#include <string_view>

inline std::string localizeError(std::string_view message)
{
    const auto translated = [message](const std::string& key, const auto&... args) {
        auto result = aurore::getStr(key, args...);
        return result == key ? std::string(message) : result;
    };

    constexpr std::string_view connection = "Connection failed: ";
    constexpr std::string_view download = "Download failed: ";
    constexpr std::string_view http = "Jellyfin returned HTTP ";
    constexpr std::string_view downloadSuffix = " for the download.";
    if (message.starts_with(connection))
        return translated("app_errors/formatted/connection", message.substr(connection.size()));
    if (message.starts_with(download))
        return translated("app_errors/formatted/download", message.substr(download.size()));
    if (message.starts_with(http)) {
        const auto detail = message.substr(http.size());
        if (detail.ends_with(downloadSuffix))
            return translated("app_errors/formatted/download_http", detail.substr(0, detail.size() - downloadSuffix.size()));
        if (detail.ends_with('.'))
            return translated("app_errors/formatted/http", detail.substr(0, detail.size() - 1));
    }
    // Exact backend messages are catalog keys. Preserve diagnostics which are not catalog keys.
    if (message.empty() || message.find_first_of("~/{}") != message.npos)
        return std::string(message);
    return translated("app_errors/" + std::string(message));
}
