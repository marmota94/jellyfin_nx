// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jellyfin.hpp"
#include <memory>
#include <nlohmann/json.hpp>

namespace jellyfin {

class RemoteControl {
public:
    explicit RemoteControl(Session session);
    ~RemoteControl();
    RemoteControl(const RemoteControl&) = delete;
    RemoteControl& operator=(const RemoteControl&) = delete;
    std::vector<nlohmann::json> poll();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace jellyfin
