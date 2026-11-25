// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aurore.hpp>
#include <memory>
#include <string>

class VideoPlayer : public aurore::Box {
public:
    VideoPlayer(const std::string& url, const std::string& authorization, const std::string& title,
                const std::string& audio, const std::string& subtitles);
    ~VideoPlayer() override;

    void tick();

private:
    struct Playback;
    std::unique_ptr<Playback> player;
};
