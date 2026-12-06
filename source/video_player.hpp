// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aurore.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include <utility>
#include <string>

enum class VideoSetting { Audio, Subtitles, Quality, Replay, Retry, SeekBack, SeekForward, NextEpisode, Chapters, SubtitleDelay, SkipSegment };

bool renderSubtitlePreview(aurore::Image& image, const std::string& text, int size, int backgroundPercent);

class VideoPlayer : public aurore::Box {
public:
    VideoPlayer(const std::string& url, const std::string& authorization, const std::string& title,
                const std::string& audio, const std::string& subtitles,
                double startSeconds = 0, double durationSeconds = 0,
                std::function<void(VideoSetting)> selectSetting = {}, bool startPaused = false,
                bool hasNextEpisode = false, bool seekable = false,
                std::function<void(double)> scrub = {});
    ~VideoPlayer() override;

    void tick();
    void stop();
    bool reload(const std::string& url, const std::string& authorization, double startSeconds, bool paused,
                bool seekable = false);
    bool seekTo(double seconds);
    bool selectTrack(bool subtitles, int jellyfinStreamIndex);
    bool setExternalSubtitle(const std::string& srt);
    bool clearExternalSubtitle();
    int activeTrack(bool subtitles) const;
    std::vector<std::pair<int,std::string>> tracks(bool subtitles) const;
    void setSubtitleStyle(int size, int backgroundPercent);
    std::string streamResolution() const;
    bool isPlaying() const;
    bool isEnded() const;
    bool isFailed() const;
    double position() const;
    bool isPaused() const;
    void setPaused(bool paused);
    void setSubtitleDelay(double seconds);
    std::optional<double> previewPosition() const;
    aurore::Image* previewImage();
#ifdef JELLYFIN_NX_AUDIO_SWITCH_PROBE
    void* diagnosticHandle() const;
#endif

private:
    struct Playback;
    std::unique_ptr<Playback> player;
};
