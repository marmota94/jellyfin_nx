// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jellyfin.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <string>
#include <type_traits>

struct Preferences {
    static constexpr char Path[] = "sdmc:/switch/jellyfin_nx/preferences.json";
    static constexpr char Backup[] = "sdmc:/switch/jellyfin_nx/preferences.bak";
    static constexpr std::array videoBitrates{
        jellyfin::VideoBitrateAuto, jellyfin::VideoBitrateOriginal, 1'000'000, 2'500'000, 5'000'000, 8'000'000};

    bool posterColors = false;
    bool groupLibraries = false;
    bool sidebarCollapsed = false;
    bool automaticUpdates = false;
    bool autoplay = false;
    bool remoteControl = false;
    int episodeLimit = 0;
    int theme = 0;
    int titleBar = 0;
    int dashboardStyle = 0;
    int shelfSize = 5;
    int dashboardSections = 15;
    int backgroundStyle = 0;
    int screenSaver = 0;
    int subtitleSize = 30;
    int subtitleBackground = 50;
    int videoBitrate = jellyfin::VideoBitrateOriginal;
    int pageSize = 30;
    std::string audio;
    std::string subtitles;
    std::string language = "auto";

    static Preferences load()
    {
        const auto readFile = [](const char* path) -> nlohmann::json {
            std::ifstream file(path, std::ios::binary);
            char bytes[2049];
            file.read(bytes, sizeof(bytes));
            if (file.bad() || file.gcount() <= 0 || file.gcount() >= static_cast<std::streamsize>(sizeof(bytes)))
                return {};
            return nlohmann::json::parse(bytes, bytes + file.gcount(), nullptr, false);
        };
        auto data = readFile(Path);
        if (!data.is_object())
            data = readFile(Backup);
        if (!data.is_object())
            return {};
        Preferences prefs;
        auto read = [&](const char* key, auto& value) {
            if (const auto it = data.find(key); it != data.end()) {
                try {
                    value = it->get<std::decay_t<decltype(value)>>();
                } catch (const nlohmann::json::exception&) {
                    // Keep the default for invalid settings.
                }
            }
        };
        read("posterColors", prefs.posterColors);
        read("groupLibraries", prefs.groupLibraries);
        read("sidebarCollapsed", prefs.sidebarCollapsed);
        read("automaticUpdates", prefs.automaticUpdates);
        read("autoplay", prefs.autoplay);
        read("remoteControl", prefs.remoteControl);
        read("episodeLimit", prefs.episodeLimit);
        if (prefs.episodeLimit < 0 || prefs.episodeLimit > 10) prefs.episodeLimit = 0;
        read("theme", prefs.theme);
        read("titleBar", prefs.titleBar);
        read("dashboardStyle", prefs.dashboardStyle);
        read("shelfSize", prefs.shelfSize);
        read("dashboardSections", prefs.dashboardSections);
        read("backgroundStyle", prefs.backgroundStyle);
        read("screenSaver", prefs.screenSaver);
        read("subtitleSize", prefs.subtitleSize);
        read("subtitleBackground", prefs.subtitleBackground);
        read("pageSize", prefs.pageSize);
        read("audio", prefs.audio);
        read("subtitles", prefs.subtitles);
        read("language", prefs.language);
        if (const auto it = data.find("videoBitrate"); it != data.end() && it->is_number_integer()) {
            const auto bitrate = it->get<std::int64_t>();
            if (std::ranges::find(videoBitrates, bitrate) != videoBitrates.end())
                prefs.videoBitrate = static_cast<int>(bitrate);
        }
        if (prefs.titleBar < 0 || prefs.titleBar > 2)
            prefs.titleBar = 0;
        if (prefs.theme < 0 || prefs.theme > 5)
            prefs.theme = 0;
        if (prefs.dashboardStyle < 0 || prefs.dashboardStyle > 3)
            prefs.dashboardStyle = 0;
        if (prefs.shelfSize < 3 || prefs.shelfSize > 5)
            prefs.shelfSize = 5;
        if (prefs.dashboardSections < 0 || prefs.dashboardSections > 15)
            prefs.dashboardSections = 15;
        if (prefs.backgroundStyle < 0 || prefs.backgroundStyle > 2)
            prefs.backgroundStyle = 0;
        if (prefs.screenSaver != 0 && prefs.screenSaver != 1 && prefs.screenSaver != 5 && prefs.screenSaver != 10)
            prefs.screenSaver = 0;
        if (prefs.subtitleSize < 20 || prefs.subtitleSize > 48)
            prefs.subtitleSize = 30;
        if (prefs.subtitleBackground < 0 || prefs.subtitleBackground > 100)
            prefs.subtitleBackground = 50;
        if (prefs.pageSize != 30 && prefs.pageSize != 50 && prefs.pageSize != 100)
            prefs.pageSize = 30;
        if (prefs.audio.size() > 64)
            prefs.audio.clear();
        if (prefs.subtitles.size() > 64)
            prefs.subtitles.clear();
        if (prefs.language != "en-US" && prefs.language != "es-419")
            prefs.language = "auto";
        return prefs;
    }

    bool save() const
    {
        constexpr char temp[] = "sdmc:/switch/jellyfin_nx/preferences.tmp";
        std::error_code error;
        std::filesystem::create_directories("sdmc:/switch/jellyfin_nx", error);
        if (error)
            return false;
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        file << nlohmann::json{{"posterColors", posterColors}, {"groupLibraries", groupLibraries}, {"automaticUpdates", automaticUpdates},
            {"autoplay", autoplay}, {"remoteControl", remoteControl}, {"episodeLimit", episodeLimit},
            {"sidebarCollapsed", sidebarCollapsed}, {"theme", theme}, {"titleBar", titleBar}, {"pageSize", pageSize},
            {"audio", audio}, {"subtitles", subtitles}, {"videoBitrate", videoBitrate},
            {"language", language}, {"dashboardStyle", dashboardStyle}, {"shelfSize", shelfSize},
            {"dashboardSections", dashboardSections}, {"backgroundStyle", backgroundStyle}, {"screenSaver", screenSaver},
            {"subtitleSize", subtitleSize}, {"subtitleBackground", subtitleBackground}}.dump();
        file.close();
        if (file) {
            std::filesystem::rename(temp, Path, error);
#ifdef __SWITCH__
            // libnx cannot rename over an existing file.
            if (error == std::errc::file_exists) {
                std::filesystem::remove(Backup, error);
                if (!error)
                    std::filesystem::rename(Path, Backup, error);
                if (!error) {
                    std::filesystem::rename(temp, Path, error);
                    if (error) {
                        std::error_code restoreError;
                        std::filesystem::rename(Backup, Path, restoreError);
                    }
                }
            }
#endif
            if (!error) {
                std::filesystem::remove(Backup, error);
                return true;
            }
        }
        std::filesystem::remove(temp, error);
        return false;
    }
};
