// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jellyfin.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#ifndef CLIENT_STATE_ROOT
#define CLIENT_STATE_ROOT "sdmc:/switch/jellyfin_nx"
#endif

// Small, serialized SD-card state shared by UI and download workers. Tokens are
// saved explicitly; passwords and arbitrary caller-provided JSON never are.
class ClientState {
public:
    using Json = nlohmann::json;
    static constexpr char OfflineServer[] = "https://offline.invalid";

    static void remember(const jellyfin::SavedLogin& login)
    {
        if (login.session.token.empty() || login.session.token.size() > 4096 ||
            login.session.deviceId.size() > 512 || login.username.size() > 512)
            throw jellyfin::Error("Invalid saved account.");
        validateSession(login.session);
        mutate([&](Json& state) {
            auto& entries = state["accounts"];
            std::erase_if(entries.get_ref<Json::array_t&>(), [&](const Json& entry) { return matches(entry, login.session); });
            entries.push_back({{"server", login.session.server}, {"userId", login.session.userId},
                               {"deviceId", login.session.deviceId}, {"token", login.session.token},
                               {"username", login.username}});
            if (entries.size() > 8) entries.erase(entries.begin());
        });
    }

    static std::vector<jellyfin::SavedLogin> accounts()
    {
        std::lock_guard lock(mutex());
        const auto state = read();
        std::vector<jellyfin::SavedLogin> result;
        for (const auto& entry : state["accounts"])
            result.push_back({{entry.at("server"), entry.at("deviceId"), entry.at("userId"), entry.at("token")}, entry.at("username")});
        return result;
    }

    static void forgetAccount(const jellyfin::Session& session)
    {
        mutate([&](Json& state) {
            std::erase_if(state["accounts"].get_ref<Json::array_t&>(), [&](const Json& entry) { return matches(entry, session); });
        });
    }

    static double delay(const jellyfin::Session& session, const std::string& itemId)
    {
        std::lock_guard lock(mutex());
        const auto state = read();
        for (const auto& entry : state["delays"])
            if (matches(entry, session) && entry["itemId"] == itemId) return entry["seconds"].get<double>();
        return 0;
    }

    static void setDelay(const jellyfin::Session& session, const std::string& itemId, double seconds)
    {
        validateSession(session);
        validateItem(itemId);
        if (!std::isfinite(seconds) || std::abs(seconds) > 600) throw jellyfin::Error("Invalid subtitle delay.");
        mutate([&](Json& state) {
            auto& entries = state["delays"];
            std::erase_if(entries.get_ref<Json::array_t&>(), [&](const Json& entry) { return matches(entry, session) && entry["itemId"] == itemId; });
            if (seconds != 0) entries.push_back({{"server", session.server}, {"userId", session.userId}, {"itemId", itemId}, {"seconds", seconds}});
        });
    }

    static void registerDownload(const jellyfin::Session& session, const jellyfin::Item& item, const std::string& path)
    {
        validateSession(session);
        validateItem(item.id);
        const auto name = filename(path);
        if (item.name.size() > 4096 || !std::isfinite(item.runtimeSeconds) || item.runtimeSeconds < 0)
            throw jellyfin::Error("Invalid offline video.");
        mutate([&](Json& state) {
            auto& entries = state["downloads"];
            if (entries.contains(name) && (!matches(entries[name], session) || entries[name]["itemId"] != item.id))
                throw jellyfin::Error("An offline filename already belongs to another video.");
            if (!entries.contains(name)) {
                auto& deleted = state["deletedDownloads"];
                const auto pending = std::ranges::find_if(deleted, [&](const Json& entry) {
                    return entry["name"] == name && matches(entry, session) && entry["itemId"] == item.id;
                });
                if (pending != deleted.end()) {
                    entries[name] = std::move(*pending);
                    deleted.erase(pending);
                    return;
                }
                entries[name] = {{"name", name}, {"server", session.server}, {"userId", session.userId},
                                 {"itemId", item.id}, {"title", item.name}, {"duration", item.runtimeSeconds},
                                 {"position", 0.0}, {"played", false}, {"dirty", false}, {"revision", 0u}};
            }
        });
    }

    static Json offline(const std::string& name)
    {
        const auto key = filename(name);
        std::lock_guard lock(mutex());
        const auto state = read();
        return state["downloads"].value(key, Json::object());
    }

    static void setPosition(const std::string& name, double position, bool played)
    {
        const auto key = filename(name);
        if (!std::isfinite(position) || position < 0) throw jellyfin::Error("Invalid playback position.");
        mutate([&](Json& state) {
            if (!state["downloads"].contains(key)) return;
            auto& entry = state["downloads"][key];
            const double duration = entry["duration"];
            entry["position"] = duration > 0 ? std::min(position, duration) : position;
            entry["played"] = played;
            entry["dirty"] = true;
            entry["revision"] = entry["revision"].get<std::uint64_t>() + 1;
        });
    }

    static std::vector<Json> pending(const jellyfin::Session& session)
    {
        std::lock_guard lock(mutex());
        const auto state = read();
        std::vector<Json> result;
        for (const auto& entry : state["deletedDownloads"])
            if (matches(entry, session)) result.push_back(entry);
        for (const auto& entry : state["downloads"])
            if (matches(entry, session) && entry["dirty"].get<bool>()) result.push_back(entry);
        return result;
    }

    // Pass the entry from pending() so a seek away and back during a network
    // request cannot acknowledge a newer local update at the same position.
    static void markSynced(const Json& update)
    {
        const auto key = filename(update.at("name").get<std::string>());
        mutate([&](Json& state) {
            const auto matchesUpdate = [&](const Json& entry) {
                return entry["name"] == key && entry["server"] == update.at("server") &&
                    entry["userId"] == update.at("userId") && entry["itemId"] == update.at("itemId") &&
                    entry["position"] == update.at("position") && entry["revision"] == update.at("revision");
            };
            auto& entries = state["downloads"];
            if (entries.contains(key) && matchesUpdate(entries[key]))
                entries[key]["dirty"] = false;
            std::erase_if(state["deletedDownloads"].get_ref<Json::array_t&>(), matchesUpdate);
        });
    }

    static void eraseDownload(const std::string& name)
    {
        const auto key = filename(name);
        mutate([&](Json& state) {
            auto& entries = state["downloads"];
            if (!entries.contains(key)) return;
            auto& entry = entries[key];
            if (entry["dirty"].get<bool>() && entry["server"] != OfflineServer)
                state["deletedDownloads"].push_back(std::move(entry));
            entries.erase(key);
        });
    }

private:
    static constexpr std::size_t MaxBytes = 2 * 1024 * 1024;
    static std::mutex& mutex() { static std::mutex value; return value; }
    static std::string path(const char* suffix = "") { return std::string(CLIENT_STATE_ROOT) + "/client-state.json" + suffix; }
    static Json empty() { return {{"version", 1}, {"accounts", Json::array()}, {"delays", Json::array()},
        {"downloads", Json::object()}, {"deletedDownloads", Json::array()}}; }

    static void validateSession(const jellyfin::Session& session)
    {
        if ((!session.server.starts_with("https://") && !session.server.starts_with("http://")) ||
            session.server.size() > 4096 || session.userId.empty() || session.userId.size() > 512)
            throw jellyfin::Error("Invalid account identity.");
    }

    static void validateItem(const std::string& itemId)
    {
        if (itemId.empty() || itemId.size() > 512) throw jellyfin::Error("Invalid media identifier.");
    }

    static std::string filename(const std::string& value)
    {
        const auto slash = value.find_last_of("/\\");
        const auto name = value.substr(slash == std::string::npos ? 0 : slash + 1);
        if (name.empty() || name == "." || name == ".." || name.size() > 255 ||
            name.find_first_of(":\r\n") != std::string::npos || name.find('\0') != std::string::npos)
            throw jellyfin::Error("Invalid offline filename.");
        return name;
    }

    static bool matches(const Json& entry, const jellyfin::Session& session)
    {
        return entry.at("server") == session.server && entry.at("userId") == session.userId;
    }

    static bool valid(const Json& state)
    {
        try {
            if (!state.is_object() || state.at("version") != 1 || !state.at("accounts").is_array() ||
                !state.at("delays").is_array() || !state.at("downloads").is_object() || state["accounts"].size() > 8 ||
                !state.at("deletedDownloads").is_array() ||
                state["delays"].size() + state["downloads"].size() + state["deletedDownloads"].size() > 2048) return false;
            for (const auto* group : {"accounts", "delays", "downloads", "deletedDownloads"}) {
                for (const auto& entry : state[group]) {
                    jellyfin::Session session{entry.at("server").get<std::string>(), "", entry.at("userId").get<std::string>(), ""};
                    validateSession(session);
                    if (std::string_view(group) == "accounts") {
                        if (entry.at("token").get<std::string>().empty() || entry.at("token").get<std::string>().size() > 4096 ||
                            entry.at("deviceId").get<std::string>().size() > 512 || entry.at("username").get<std::string>().size() > 512) return false;
                    } else {
                        validateItem(entry.at("itemId").get<std::string>());
                        if (std::string_view(group) == "delays") {
                            const auto seconds = entry.at("seconds").get<double>();
                            if (!std::isfinite(seconds) || std::abs(seconds) > 600) return false;
                        } else {
                            const auto name = entry.at("name").get<std::string>();
                            if (filename(name) != name || entry.at("title").get<std::string>().size() > 4096) return false;
                            if (std::string_view(group) == "downloads" && state["downloads"].at(name) != entry) return false;
                            for (const auto* field : {"position", "duration"}) {
                                const auto seconds = entry.at(field).get<double>();
                                if (!std::isfinite(seconds) || seconds < 0) return false;
                            }
                            if (!entry.at("played").is_boolean() || !entry.at("dirty").is_boolean() || !entry.at("revision").is_number_unsigned()) return false;
                            if (std::string_view(group) == "deletedDownloads" && !entry["dirty"].get<bool>()) return false;
                        }
                    }
                }
            }
            return true;
        } catch (const std::exception&) { return false; }
    }

    static Json read(const char** recoveredSuffix = nullptr)
    {
        bool exists = false;
        const auto close = [](FILE* file) { std::fclose(file); };
        for (const auto* suffix : {"", ".bak", ".tmp"}) {
            std::unique_ptr<FILE, decltype(close)> file(std::fopen(path(suffix).c_str(), "rb"), close);
            if (!file) {
                if (errno != ENOENT) throw jellyfin::Error("Could not read client state.");
                continue;
            }
            exists = true;
            std::string data(MaxBytes + 1, '\0');
            const auto size = std::fread(data.data(), 1, data.size(), file.get());
            const bool failed = std::ferror(file.get());
            file.reset();
            if (failed || size > MaxBytes) continue;
            auto state = Json::parse(data.begin(), data.begin() + size, nullptr, false);
            if (state.is_object() && !state.contains("deletedDownloads"))
                state["deletedDownloads"] = Json::array();
            if (valid(state)) {
                if (recoveredSuffix) *recoveredSuffix = suffix;
                return state;
            }
        }
        if (exists) throw jellyfin::Error("Client state is damaged and could not be recovered.");
        return empty();
    }

    template<class Change> static void mutate(Change change)
    {
        std::lock_guard lock(mutex());
        const char* recoveredSuffix = "";
        auto state = read(&recoveredSuffix);
        change(state);
        if (!valid(state)) throw jellyfin::Error("Client state storage limit exceeded.");
        const auto data = state.dump();
        if (data.size() > MaxBytes) throw jellyfin::Error("Client state storage limit exceeded.");
        std::error_code error;
        std::filesystem::create_directories(CLIENT_STATE_ROOT, error);
        if (error) throw jellyfin::Error("Could not prepare client state.");
        if (*recoveredSuffix) {
            // Preserve the last valid state before reusing its recovery filename.
            if ((::unlink(path().c_str()) != 0 && errno != ENOENT) ||
                std::rename(path(recoveredSuffix).c_str(), path().c_str()) != 0)
                throw jellyfin::Error("Could not restore client state.");
        }
        if (::unlink(path(".tmp").c_str()) != 0 && errno != ENOENT) throw jellyfin::Error("Could not prepare client state.");
        const int fd = ::open(path(".tmp").c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) throw jellyfin::Error("Could not write client state.");
        std::size_t sent = 0;
        while (sent < data.size()) {
            const auto written = ::write(fd, data.data() + sent, data.size() - sent);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) break;
            sent += static_cast<std::size_t>(written);
        }
        const bool flushed = sent == data.size() && ::fsync(fd) == 0;
        const bool closed = ::close(fd) == 0;
        if (!flushed || !closed) {
            ::unlink(path(".tmp").c_str());
            throw jellyfin::Error("Could not flush client state.");
        }
        // libnx cannot rename over an existing target. Retain a recovery copy
        // through the gap, and remove it after success (especially on sign-out).
        if (::unlink(path(".bak").c_str()) != 0 && errno != ENOENT) throw jellyfin::Error("Could not rotate client state.");
        if (std::rename(path().c_str(), path(".bak").c_str()) != 0 && errno != ENOENT) throw jellyfin::Error("Could not rotate client state.");
        if (std::rename(path(".tmp").c_str(), path().c_str()) != 0) {
            std::rename(path(".bak").c_str(), path().c_str());
            throw jellyfin::Error("Could not install client state.");
        }
        ::unlink(path(".bak").c_str());
    }
};
