// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jellyfin.hpp"
#include <cstddef>
#include <memory>
#include <nlohmann/json.hpp>

namespace jellyfin {

// A LAN browser remote. Only this object holds the Jellyfin credentials.
class LocalRemote {
public:
    LocalRemote(Session session, std::string pairingKey, std::uint16_t port = 8080);
    ~LocalRemote();
    LocalRemote(const LocalRemote&) = delete;
    LocalRemote& operator=(const LocalRemote&) = delete;
    std::string address() const;
    std::string pairingUrl() const;
    const std::string& pairingKey() const;
    std::vector<nlohmann::json> poll(std::size_t limit);
    void setStatus(nlohmann::json status);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace jellyfin
