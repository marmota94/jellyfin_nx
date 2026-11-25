// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace jellyfin {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
    long status = 0;
};

struct Session {
    std::string server;
    std::string deviceId;
    std::string userId;
    std::string token;
};

struct SavedLogin {
    Session session;
    std::string username;
};

struct Item {
    std::string id;
    std::string name;
    std::string type;
    std::string collection;
    std::string overview;
    std::string posterTag;
    int year = 0;
    bool folder = false;
};

struct Page {
    std::vector<Item> items;
    int total = 0;
};

std::string serverUrl(std::string address);
void checkServer(const std::string& server);
Session signIn(const std::string& server, const std::string& deviceId,
               const std::string& username, const std::string& password);
std::optional<SavedLogin> loadLogin();
void saveLogin(const Session& session, const std::string& username);
void forgetLogin();
Page libraries(const Session& session);
Page children(const Session& session, const std::string& parent, int start, int limit,
              const std::string& search = {});
std::string poster(const Session& session, const std::string& itemId, const std::string& tag);
void signOut(const Session& session);

} // namespace jellyfin
