// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aurore.hpp>
#include <memory>
#include <vector>

#include "jellyfin.hpp"

class MusicPlayer : public aurore::Box {
public:
    enum class RepeatMode { Off, All, One };
    static constexpr std::size_t MaximumQueueSize = 512;
    MusicPlayer(const jellyfin::Session& session, const jellyfin::Item& item);
    MusicPlayer(const jellyfin::Session& session, std::vector<jellyfin::Item> queue,
                std::size_t initialIndex = 0);
    ~MusicPlayer() override;

    void tick();
    void stop();
    void wait();
    void setPaused(bool paused);
    bool seekTo(double seconds);
    double position() const;
    bool isPaused() const;
    bool appendTracks(std::vector<jellyfin::Item> tracks, bool playNext);
    bool nextTrack();
    bool previousTrack();
    void setShuffle(bool enabled);
    bool shuffle() const;
    void setRepeatMode(RepeatMode mode);
    RepeatMode repeatMode() const;
    std::size_t queueIndex() const;
    std::size_t queueSize() const;
    const jellyfin::Item& currentTrack() const;

private:
    struct Playback;
    std::unique_ptr<Playback> player;
};
