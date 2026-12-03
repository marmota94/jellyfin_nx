// SPDX-License-Identifier: GPL-3.0-or-later
#include "diagnostics.hpp"

#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <sys/stat.h>

namespace diagnostics {
namespace {

constexpr long MaxLogBytes = 256 * 1024;
std::mutex logMutex;
std::string currentPath;
std::string previousPath;

void write(const char* component, const char* event, const long* code) noexcept
{
    std::lock_guard lock(logMutex);
    if (currentPath.empty())
        return;

    auto* file = std::fopen(currentPath.c_str(), "ab");
    if (!file)
        return;
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return;
    }
    const long size = std::ftell(file);
    char timestamp[24] = "unknown-time";
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    if (gmtime_r(&now, &utc))
        std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    char line[192];
    const int length = code
        ? std::snprintf(line, sizeof(line), "%s %s %s code=%ld\n", timestamp, component, event, *code)
        : std::snprintf(line, sizeof(line), "%s %s %s\n", timestamp, component, event);
    if (size < 0 || length < 0 || static_cast<size_t>(length) >= sizeof(line)) {
        std::fclose(file);
        return;
    }
    if (size > MaxLogBytes - length) {
        std::fclose(file);
        std::remove(previousPath.c_str());
        if (std::rename(currentPath.c_str(), previousPath.c_str()) != 0)
            return;
        file = std::fopen(currentPath.c_str(), "ab");
        if (!file)
            return;
    }
    std::fwrite(line, 1, static_cast<size_t>(length), file);
    std::fclose(file);
}

} // namespace

void start(const char* directory) noexcept
{
    try {
        const std::string base(directory);
        auto current = base + "/jellyfin-nx.log";
        auto previous = base + "/jellyfin-nx.previous.log";
        std::lock_guard lock(logMutex);
        mkdir(base.c_str(), 0700);
        currentPath.swap(current);
        previousPath.swap(previous);
    } catch (...) {
        // A diagnostic file must not prevent the app from starting.
    }
}

void log(const char* component, const char* event) noexcept
{
    write(component, event, nullptr);
}

void log(const char* component, const char* event, long code) noexcept
{
    write(component, event, &code);
}

} // namespace diagnostics
