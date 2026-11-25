// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aurore.hpp>
#include <memory>

#include "jellyfin.hpp"

class MusicPlayer : public aurore::Box {
public:
    MusicPlayer(const jellyfin::Session& session, const jellyfin::Item& item);
    ~MusicPlayer() override;

    void tick();
    void stop();
    void wait();

private:
    struct Playback;
    std::unique_ptr<Playback> player;
};
