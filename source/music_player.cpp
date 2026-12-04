// SPDX-License-Identifier: GPL-3.0-or-later
#include "music_player.hpp"
#include "diagnostics.hpp"

#include "localized_error.hpp"
#include "poster_gallery.hpp"

#include <SDL.h>
#include <SDL_mixer.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <iterator>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

using namespace aurore;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

struct LyricLine {
    std::string text;
    double seconds = -1;
};

std::vector<LyricLine> parseLyrics(const std::string& data)
{
    const auto response = Json::parse(data, nullptr, false);
    if (!response.is_object() || !response.contains("Lyrics") || !response["Lyrics"].is_array())
        return {};

    std::vector<LyricLine> lines;
    for (const auto& row : response["Lyrics"]) {
        if (!row.is_object() || !row.contains("Text") || !row["Text"].is_string())
            continue;
        auto& line = lines.emplace_back(LyricLine{row["Text"].get<std::string>()});
        if (row.contains("Start") && row["Start"].is_number_integer()) {
            const double ticks = row["Start"].get<double>();
            if (ticks >= 0)
                line.seconds = ticks / 10'000'000.0;
        }
    }

    if (std::ranges::any_of(lines, [](const LyricLine& line) { return line.seconds >= 0; })) {
        std::erase_if(lines, [](const LyricLine& line) { return line.seconds < 0; });
        std::ranges::stable_sort(lines, {}, &LyricLine::seconds);
    }
    return lines;
}

class Visualizer : public View {
public:
    Visualizer()
    {
        setId("music-waveform");
        setHeight(70);
        setAccessibilityLabel("music/waveform"_i18n);
    }

    static void SDLCALL receive(void* context, Uint8* stream, int size)
    {
        auto& visualizer = *static_cast<Visualizer*>(context);
        const auto* samples = reinterpret_cast<const Sint16*>(stream);
        const auto frames = static_cast<std::size_t>(size) / (2 * sizeof(Sint16));
        if (!visualizer.playing.load(std::memory_order_relaxed))
            return;
        visualizer.renderedFrames.fetch_add(frames, std::memory_order_relaxed);
        auto& bars = visualizer.bars;
        for (std::size_t band = 0; band < bars.size(); ++band) {
            int peak = 0;
            const auto end = frames * (band + 1) / bars.size();
            for (auto frame = frames * band / bars.size(); frame < end; ++frame) {
                peak = std::max({peak, std::abs(samples[2 * frame]), std::abs(samples[2 * frame + 1])});
            }
            bars[band].store(peak, std::memory_order_relaxed);
        }
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, Style, FrameContext* ctx) override
    {
        if (!width || !height)
            return;
        const float spacing = width / bars.size();
        nvgBeginPath(vg);
        for (std::size_t i = 0; i < bars.size(); ++i) {
            const float amplitude = playing ? bars[i].load(std::memory_order_relaxed) / 32768.0f : 0;
            displayed[i] += (amplitude - displayed[i]) * (amplitude > displayed[i] ? 0.50f : 0.18f);
            const float barHeight = 3 + std::sqrt(displayed[i]) * (height - 3);
            nvgRoundedRect(vg, x + i * spacing, y + (height - barHeight) / 2, spacing * 0.64f, barHeight, 2);
        }
        nvgFillColor(vg, a(ctx->theme["cadran/teal"]));
        nvgFill(vg);
    }

    bool moving() const
    {
        return playing || std::ranges::any_of(displayed, [](float amp) { return amp > 0.002f; });
    }

    std::size_t frames() const { return renderedFrames.load(std::memory_order_relaxed); }
    std::atomic<bool> playing = false;

private:
    static constexpr std::size_t BarCount = 24;
    std::array<std::atomic<int>, BarCount> bars{};
    std::atomic<std::size_t> renderedFrames = 0;
    std::array<float, BarCount> displayed{};
};

Label* addLabel(Box* box, const std::string& text, float size, const char* color = "cadran/text")
{
    auto* label = new Label();
    label->setFontSize(size);
    label->setThemeColor("textColor", color);
    label->setText(text);
    box->addView(label);
    return label;
}

void setMusicButtonIcon(Button* button, const std::string& text, const char* glyph)
{
    const int icons = Application::getFont(FONT_MATERIAL_ICONS);
    if (icons >= 0) {
        auto* symbol = static_cast<Label*>(button->getView("aurore/button/label"));
        symbol->setFont(icons);
        symbol->setFontSize(28);
        button->setDimensions(56, 52);
        button->setPadding(0);
        button->setText(glyph);
    } else {
        button->setText(text);
    }
    button->setAccessibilityLabel(text);
    button->updateActionHint(BUTTON_A, text);
}

Button* addButton(Box* row, const std::string& id, const std::string& text, const char* glyph,
                  std::function<void()> click)
{
    auto* button = new Button();
    button->setId(id);
    button->setMinHeight(48);
    button->setStyle(id == "music-play" ? &BUTTONSTYLE_PRIMARY : &BUTTONSTYLE_BORDERED);
    button->registerClickAction([click = std::move(click)](View*) {
        click();
        return true;
    });
    setMusicButtonIcon(button, text, glyph);
    row->addView(button);
    return button;
}

struct TrackExtras {
    std::vector<LyricLine> lyrics;
    std::string cover;
};

} // namespace

struct MusicPlayer::Playback {
    Playback(MusicPlayer& view, const jellyfin::Session& session, std::vector<jellyfin::Item> items, std::size_t initialIndex)
        : session(session), queue(std::move(items)), current(initialIndex)
    {
        if (queue.empty() || queue.size() > MusicPlayer::MaximumQueueSize || current >= queue.size() ||
            std::ranges::any_of(queue, [](const auto& item) { return item.folder || item.id.empty(); }))
            throw std::invalid_argument("Choose a music queue of 1 to 512 individual tracks.");
        order.resize(queue.size());
        std::iota(order.begin(), order.end(), 0);
        cursor = current;
        const auto& item = queue[current];
        duration = item.runtimeSeconds;
        view.setGrow(1);
        view.setJustifyContent(JustifyContent::CENTER);

        const bool compact = Application::getWidthClass() == WidthClass::COMPACT;
        const float coverSize = compact ? 184 : 270;
        auto* content = new Box(Axis::ROW);
        content->setGap(compact ? 12 : 24);
        view.addView(content);

        auto* left = new Box(Axis::COLUMN);
        left->setWidth(coverSize + 28);
        left->setPadding(14);
        left->setShrink(0);
        left->setGap(compact ? 8 : 12);
        left->setCornerRadius(18);
        left->setThemeColor("backgroundColor", "cadran/surf");
        content->addView(left);

        auto* artwork = new Box(Axis::COLUMN);
        artwork->setDimensions(coverSize, coverSize);
        artwork->setAlignItems(AlignItems::CENTER);
        artwork->setJustifyContent(JustifyContent::CENTER);
        artwork->setCornerRadius(14);
        artwork->setThemeColor("backgroundColor", "cadran/surf2");
        left->addView(artwork);

        placeholder = new CadranIcon();
        placeholder->setIcon("activity");
        placeholder->setThemeColor("color", "cadran/text3");
        placeholder->setDimensions(72, 72);
        artwork->addView(placeholder);

        image = new Image();
        image->setId("music-cover");
        image->setDimensions(coverSize, coverSize);
        image->setScalingType(ImageScalingType::FIT);
        image->setCornerRadius(14);
        image->setVisibility(Visibility::GONE);
        artwork->addView(image);

        visualizer = new Visualizer();
        visualizer->setHeight(compact ? 24 : 40);
        left->addView(visualizer);

        auto* timeline = new Box(Axis::ROW);
        timeline->setId("music-timeline");
        timeline->setHeight(4);
        timeline->setCornerRadius(2);
        timeline->setThemeColor("backgroundColor", "cadran/surf2");
        timelineFill = new Rectangle();
        timelineFill->setHeight(4);
        timelineFill->setWidthPercentage(0);
        timelineFill->setCornerRadius(2);
        timelineFill->setThemeColor("color", "cadran/teal");
        timeline->addView(timelineFill);
        left->addView(timeline);

        auto* transport = new Box(Axis::ROW);
        transport->setAlignItems(AlignItems::CENTER);
        transport->setJustifyContent(JustifyContent::CENTER);
        transport->setGap(12);
        left->addView(transport);
        backButton = addButton(transport, "music-back-10", getStr("music/seek_back", 10), "\uE059", [this] { seek(-10); });
        playButton = addButton(transport, "music-play", "music/pause"_i18n, "\uE034", [this] { toggle(); });
        nextButton = addButton(transport, "music-next-10", getStr("music/seek_forward", 10), "\uE056", [this] { seek(10); });
        transport->setDefaultFocusedIndex(1);
        updateTransport();

        auto* queueTransport = new Box(Axis::ROW);
        queueTransport->setGap(8);
        queueTransport->setJustifyContent(JustifyContent::CENTER);
        left->addView(queueTransport);
        previousTrackButton = addButton(queueTransport, "music-previous-track", "music/previous_track"_i18n, "\uE045",
                                       [this] { moveTrack(-1); });
        nextTrackButton = addButton(queueTransport, "music-next-track", "music/next_track"_i18n, "\uE044",
                                   [this] { moveTrack(1); });
        auto* queueModes = new Box(Axis::ROW);
        queueModes->setGap(8);
        left->addView(queueModes);
        const auto modeButton = [&](const char* id, auto click) {
            auto* button = new Button();
            button->setId(id);
            button->setGrow(1);
            button->setWidth(0);
            button->setMinHeight(44);
            button->setFontSize(compact ? 13 : 16);
            button->setStyle(&BUTTONSTYLE_BORDERED);
            button->registerClickAction([click](View*) { click();return true; });
            queueModes->addView(button);return button;
        };
        shuffleButton = modeButton("music-shuffle", [this] { setShuffle(!shuffled); });
        repeatButton = modeButton("music-repeat", [this] {
            repeat = repeat == MusicPlayer::RepeatMode::Off ? MusicPlayer::RepeatMode::All :
                     repeat == MusicPlayer::RepeatMode::All ? MusicPlayer::RepeatMode::One : MusicPlayer::RepeatMode::Off;
            updateQueue();
        });

        auto* right = new Box(Axis::COLUMN);
        right->setWidth(0);
        right->setGrow(1);
        right->setGap(compact ? 8 : 14);
        content->addView(right);

        title = addLabel(right, item.name, compact ? 26 : 36);
        title->setSingleLine(true);
        queueStatus = addLabel(right, "", 16, "cadran/text2");
        status = addLabel(right, "music/preparing"_i18n, 17, "cadran/text2");
        status->setId("music-status");

        auto* lyricsPanel = new Box(Axis::COLUMN);
        lyricsPanel->setGrow(1);
        lyricsPanel->setGap(compact ? 7 : 12);
        lyricsPanel->setMinHeight(compact ? 185 : 264);
        lyricsPanel->setPadding(compact ? 14 : 22);
        lyricsPanel->setCornerRadius(18);
        lyricsPanel->setThemeColor("backgroundColor", "cadran/surf");
        right->addView(lyricsPanel);
        lyricStatus = addLabel(lyricsPanel, "music/loading_lyrics"_i18n, 17, "cadran/text2");
        auto* lyricWindow = new Box(Axis::COLUMN);
        lyricWindow->setGrow(1);
        lyricWindow->setJustifyContent(JustifyContent::CENTER);
        lyricWindow->setGap(compact ? 6 : 9);
        lyricsPanel->addView(lyricWindow);
        for (std::size_t i = 0; i < lyricLabels.size(); ++i) {
            const bool current = i == 1;
            lyricLabels[i] = addLabel(lyricWindow, "", current ? (compact ? 24 : 31) : (compact ? 16 : 20),
                                      current ? "cadran/text" : "cadran/text2");
            if (!current || compact)
                lyricLabels[i]->setSingleLine(true);
            else
                lyricLabels[i]->setMaxHeight(84);
        }
        lyricLabels[1]->setId("music-current-lyric");

        updateQueue();
        startTrack();
    }

    void startTrack()
    {
        // A previous request may still be reading into Playback-owned state.
        // Cancel and join both jobs before resetting that state or starting audio.
        stop();
        wait();
        audioJob = {};
        extrasJob = {};
        cancelled.store(false,std::memory_order_relaxed);
        requestedPosition.reset();
        ended=false;position=0;positionFrame=visualizer->frames();audioFrequency=0;
        duration=queue[current].runtimeSeconds;timelineProgress=-1;lastSecond=-1;
        lastPlaying=false;lastEnded=false;activeLine=-2;synced=false;lyricFade=0;
        lyrics.clear();
        for(auto* line:lyricLabels) line->setText("");
        image->clear();image->setVisibility(Visibility::GONE);placeholder->setVisibility(Visibility::VISIBLE);
        title->setText(queue[current].name);status->setText("music/preparing"_i18n);
        lyricStatus->setText("music/loading_lyrics"_i18n);timelineFill->setWidthPercentage(0);
        updateTransport();updateQueue();
        const auto item=queue[current];
        const auto connection=session;

        // shortcut: buffer one bounded MP3 before playing, use streaming decode for longer recordings.
        diagnostics::log("music", "loading");
        try {
            audioJob = std::async(std::launch::async, [this, connection, item] {
                return jellyfin::audioStream(connection, item, cancelled);
            });
        } catch (const std::system_error&) {
            diagnostics::log("music", "audio_job_failed");
            status->setText("music/prepare_failed"_i18n);
        }
        try {
            extrasJob = std::async(std::launch::async, [this, connection, item] {
                TrackExtras extras;
                try {
                    extras.lyrics = parseLyrics(jellyfin::lyrics(connection, item, &cancelled));
                } catch (const jellyfin::Error& error) {
                    if (!cancelled.load(std::memory_order_relaxed))
                        diagnostics::log("music", "lyrics_request_failed", error.status);
                    // A lyrics request failure must not interrupt playback.
                }
                if (!cancelled.load(std::memory_order_relaxed) && !item.posterTag.empty()) {
                    try {
                        const auto& coverId = item.posterId.empty() ? item.id : item.posterId;
                        extras.cover = jellyfin::poster(connection, coverId, item.posterTag, &cancelled);
                    } catch (const jellyfin::Error& error) {
                        if (!cancelled.load(std::memory_order_relaxed))
                            diagnostics::log("music", "cover_request_failed", error.status);
                        // A missing cover leaves the placeholder visible.
                    }
                }
                return extras;
            });
        } catch (const std::system_error&) {
            diagnostics::log("music", "extras_job_failed");
            lyricStatus->setText("music/no_lyrics"_i18n);
        }
    }

    ~Playback()
    {
        stop();
        wait();
    }

    void wait()
    {
        if (audioJob.valid())
            audioJob.wait();
        if (extrasJob.valid())
            extrasJob.wait();
    }

    void closeAudio()
    {
        if (opened) {
            Mix_HaltMusic();
            Mix_SetPostMix(nullptr, nullptr);
        }
        if (music)
            Mix_FreeMusic(std::exchange(music, nullptr));
        if (std::exchange(opened, false))
            Mix_CloseAudio();
        if (std::exchange(mixerStarted, false))
            Mix_Quit();
        if (std::exchange(sdlStarted, false))
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
        audioFrequency = 0;
        audio.clear();
    }

    void stop()
    {
        if (!cancelled.exchange(true, std::memory_order_relaxed))
            diagnostics::log("music", "stopped");
        closeAudio();
        visualizer->playing = false;
    }

    void openAudio()
    {
        if (audio.empty()) {
            diagnostics::log("music", "audio_empty");
            throw std::runtime_error("Jellyfin returned no audio.");
        }
        if (const int result = SDL_InitSubSystem(SDL_INIT_AUDIO); result != 0) {
            diagnostics::log("music", "sdl_init_failed", result);
            throw std::runtime_error("Audio output is unavailable.");
        }
        sdlStarted = true;
        const int codecs = Mix_Init(MIX_INIT_MP3);
        mixerStarted = true;
        // SDL_mixer 2.0.4 seeks MP3 frames using the mixer rate. Keep it equal to
        // the 48 kHz stream selected by Jellyfin, even if the device differs.
        if (!(codecs & MIX_INIT_MP3)) {
            diagnostics::log("music", "mp3_decoder_unavailable");
            throw std::runtime_error("Could not start the MP3 player.");
        }
        if (const int result = Mix_OpenAudioDevice(48000, AUDIO_S16SYS, 2, 2048, nullptr, 0); result != 0) {
            diagnostics::log("music", "mixer_open_failed", result);
            throw std::runtime_error("Could not start the MP3 player.");
        }
        opened = true;

        Uint16 format = 0;
        int frequency = 0;
        int channels = 0;
        if (Mix_QuerySpec(&frequency, &format, &channels) && format == AUDIO_S16SYS && channels == 2) {
            audioFrequency = frequency;
            Mix_SetPostMix(&Visualizer::receive, visualizer);
        }
        auto* source = SDL_RWFromConstMem(audio.data(), static_cast<int>(audio.size()));
        if (source)
            music = Mix_LoadMUS_RW(source, 1);
        if (!music) {
            diagnostics::log("music", "mp3_load_failed");
            throw std::runtime_error("Could not play this track.");
        }
        if (const int result = Mix_PlayMusic(music, 0); result != 0) {
            diagnostics::log("music", "mixer_play_failed", result);
            throw std::runtime_error("Could not play this track.");
        }
        diagnostics::log("music", "playback_started");
        resetClock(0);
        if (desiredPaused)
            Mix_PauseMusic();
        visualizer->playing = !desiredPaused;
#if SDL_MIXER_VERSION_ATLEAST(2, 6, 0)
        if (duration <= 0)
            duration = Mix_MusicDuration(music);
#endif
        if (requestedPosition) {
            const double target = *requestedPosition;
            requestedPosition.reset();
            seekTo(target);
        }
        updateTransport();
    }

    double elapsed() const
    {
        if (!visualizer->playing)
            return position;
        if (audioFrequency > 0)
            return position + static_cast<double>(visualizer->frames() - positionFrame) / audioFrequency;
        return position + std::chrono::duration<double>(Clock::now() - started).count();
    }

    void resetClock(double time)
    {
        position = time;
        positionFrame = visualizer->frames();
        started = Clock::now();
    }

    void updateTransport()
    {
        playButton->setState(music ? ButtonState::ENABLED : ButtonState::DISABLED);
        backButton->setState(music && !ended ? ButtonState::ENABLED : ButtonState::DISABLED);
        nextButton->setState(music && !ended ? ButtonState::ENABLED : ButtonState::DISABLED);
        if (ended)
            setMusicButtonIcon(playButton, "music/replay"_i18n, "\uE042");
        else if (visualizer->playing)
            setMusicButtonIcon(playButton, "music/pause"_i18n, "\uE034");
        else
            setMusicButtonIcon(playButton, "music/resume"_i18n, "\uE037");
    }

    void updateQueue()
    {
        if (!queueStatus) return;
        queueStatus->setText(getStr("music/queue_position", cursor + 1, queue.size()));
        shuffleButton->setText(getStr(shuffled ? "music/shuffle_on" : "music/shuffle_off"));
        repeatButton->setText(getStr(repeat == MusicPlayer::RepeatMode::Off ? "music/repeat_off" :
                                    repeat == MusicPlayer::RepeatMode::All ? "music/repeat_all" : "music/repeat_one"));
        previousTrackButton->setState(cursor>0 || repeat==MusicPlayer::RepeatMode::All ? ButtonState::ENABLED : ButtonState::DISABLED);
        nextTrackButton->setState(cursor+1<order.size() || repeat==MusicPlayer::RepeatMode::All ? ButtonState::ENABLED : ButtonState::DISABLED);
    }

    void setShuffle(bool enabled)
    {
        if (shuffled == enabled)
            return;
        shuffled = enabled;
        std::iota(order.begin(), order.end(), 0);
        if (shuffled) {
            std::swap(order[0], order[current]);
            std::shuffle(order.begin() + 1, order.end(), random);
            cursor = 0;
        } else {
            cursor = current;
        }
        updateQueue();
    }

    bool moveTrack(int direction, bool automatic = false)
    {
        if (cancelled.load(std::memory_order_relaxed))
            return false;
        if (automatic && repeat == MusicPlayer::RepeatMode::One) {
            startTrack();
            return true;
        }
        auto next = static_cast<std::ptrdiff_t>(cursor) + direction;
        if (next < 0 || next >= static_cast<std::ptrdiff_t>(order.size())) {
            if (repeat != MusicPlayer::RepeatMode::All)
                return false;
            next = next < 0 ? static_cast<std::ptrdiff_t>(order.size() - 1) : 0;
        }
        cursor = static_cast<std::size_t>(next);
        current = order[cursor];
        startTrack();
        return true;
    }

    bool appendTracks(std::vector<jellyfin::Item> tracks, bool playNext)
    {
        if (cancelled.load(std::memory_order_relaxed) || tracks.size() > MusicPlayer::MaximumQueueSize - queue.size() ||
            std::ranges::any_of(tracks, [](const auto& item) { return item.folder || item.id.empty(); }))
            return false;
        if (tracks.empty())
            return true;
        const auto insertion = playNext ? current + 1 : queue.size();
        const auto count = tracks.size();
        auto newQueue = queue;
        auto newOrder = order;
        newQueue.insert(newQueue.begin() + insertion, std::make_move_iterator(tracks.begin()), std::make_move_iterator(tracks.end()));
        for (auto& index : newOrder)
            if (index >= insertion) index += count;
        std::vector<std::size_t> added(count);
        std::iota(added.begin(), added.end(), insertion);
        newOrder.insert(playNext ? newOrder.begin() + cursor + 1 : newOrder.end(), added.begin(), added.end());
        queue.swap(newQueue);
        order.swap(newOrder);
        updateQueue();
        return true;
    }

    void setPaused(bool paused)
    {
        desiredPaused = paused;
        if (!music || cancelled.load(std::memory_order_relaxed))
            return;
        if (ended || !Mix_PlayingMusic()) {
            if (paused)
                return;
            if (const int result = Mix_PlayMusic(music, 0); result != 0) {
                diagnostics::log("music", "mixer_replay_failed", result);
                status->setText("music/replay_failed"_i18n);
                return;
            }
            resetClock(0);
            ended = false;
        }
        if (paused && visualizer->playing) {
            const double current = elapsed();
            visualizer->playing = false;
            Mix_PauseMusic();
            resetClock(current);
            updateTransport();
            return;
        } else if (!paused && !visualizer->playing) {
            resetClock(position);
            Mix_ResumeMusic();
        }
        visualizer->playing = !paused;
        updateTransport();
    }

    void toggle()
    {
        setPaused(ended ? false : !desiredPaused);
    }

    void seek(double offset)
    {
        if (!music || ended || !Mix_PlayingMusic())
            return;
        const double current = elapsed();
        double target = std::max(0.0, current + offset);
        if (offset > 0 && duration > 0)
            target = std::min(target, std::max(0.0, duration - 0.1));
        if (offset > 0 ? target <= current : target >= current)
            return;
        seekTo(target);
    }

    bool seekTo(double target)
    {
        if (!std::isfinite(target) || cancelled.load(std::memory_order_relaxed))
            return false;
        target = std::max(0.0, target);
        if (duration > 0)
            target = std::min(target, std::max(0.0, duration - 0.1));
        if (!music) {
            if (!audioJob.valid()) return false;
            requestedPosition = target;
            return true;
        }
        const bool wasEnded = ended;
        const bool wasPlaying = visualizer->playing.exchange(false);
        if (wasPlaying)
            Mix_PauseMusic();
        if (wasEnded) {
            if (Mix_PlayMusic(music, 0) != 0)
                return false;
            Mix_PauseMusic();
        }
        bool success = false;
        if (const int result = Mix_SetMusicPosition(target); result == 0) {
            diagnostics::log("music", "seek");
            resetClock(target);
            updateLyrics(target);
            ended = false;
            success = true;
        } else {
            diagnostics::log("music", "mixer_seek_failed", result);
            status->setText("music/seek_failed"_i18n);
            if (wasEnded)
                Mix_HaltMusic();
        }
        if (wasPlaying || (wasEnded && success && !desiredPaused)) {
            visualizer->playing = true;
            Mix_ResumeMusic();
        }
        updateTransport();
        return success;
    }

    void updateLyrics(double time)
    {
        if (lyrics.empty())
            return;
        const auto next = std::ranges::upper_bound(lyrics, time, {}, &LyricLine::seconds);
        const auto line = synced ? next - lyrics.begin() - 1 : 0;
        if (line != activeLine) {
            activeLine = line;
            lyricChange = Clock::now();
            lyricFade = 0;
            for (std::size_t row = 0; row < lyricLabels.size(); ++row) {
                const auto index = line + static_cast<std::ptrdiff_t>(row) - (synced ? 1 : 0);
                lyricLabels[row]->setText(index >= 0 && index < std::ssize(lyrics) ? lyrics[index].text : "");
            }
        }
        if (synced && lyricFade < 1) {
            lyricFade = Application::getReduceMotion() ? 1
                : std::chrono::duration<float>(Clock::now() - lyricChange).count() / 0.22f;
            lyricLabels[1]->setAlpha(std::lerp(0.45f, 1.0f, std::min(1.0f, lyricFade)));
            Application::requestRedraw();
        }
    }

    void tick()
    {
        if (cancelled.load(std::memory_order_relaxed))
            return;
        if (visualizer->moving())
            Application::requestRedraw();
        if (audioJob.valid() && audioJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                audio = audioJob.get();
                diagnostics::log("music", "audio_ready");
                openAudio();
            } catch (const jellyfin::Error& error) {
                diagnostics::log("music", "audio_request_failed", error.status);
                status->setText(localizeError(error.what()));
                closeAudio();
            } catch (const std::exception&) {
                diagnostics::log("music", "playback_failed");
                status->setText("music/play_failed"_i18n);
                closeAudio();
            }
        }
        if (extrasJob.valid() && extrasJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                auto extras = extrasJob.get();
                lyrics = std::move(extras.lyrics);
                synced = !lyrics.empty() && lyrics.front().seconds >= 0;
                lyricStatus->setText(getStr(lyrics.empty() ? "music/no_lyrics" : synced ? "music/synced_lyrics" : "music/lyrics_preview"));
                if (PosterGallery::loadImage(image, extras.cover)) {
                    placeholder->setVisibility(Visibility::GONE);
                    image->setVisibility(Visibility::VISIBLE);
                }
            } catch (const std::exception&) {
                diagnostics::log("music", "extras_failed");
                lyricStatus->setText("music/no_lyrics"_i18n);
            }
        }
        if (music && !ended && !Mix_PlayingMusic()) {
            diagnostics::log("music", "ended");
            const double current = duration > 0 ? duration : elapsed();
            visualizer->playing = false;
            resetClock(current);
            ended = true;
            updateTransport();
            if(moveTrack(1,true)) return;
        }
        const double time = elapsed();
        if (music) {
            const int seconds = static_cast<int>(time);
            if (seconds != lastSecond || visualizer->playing != lastPlaying || ended != lastEnded) {
                status->setText(getStr(ended ? "music/finished" : visualizer->playing ? "music/playing" : "music/paused",
                    seconds / 60, seconds % 60));
                lastSecond = seconds;
                lastPlaying = visualizer->playing;
                lastEnded = ended;
            }
            if (duration > 0) {
                const int progress = static_cast<int>(std::clamp(time / duration, 0.0, 1.0) * 1000);
                if (progress != timelineProgress) {
                    timelineProgress = progress;
                    timelineFill->setWidthPercentage(progress * 0.1f);
                }
            }
            updateLyrics(time);
        }
    }

    Label* status = nullptr;
    Label* title = nullptr;
    Label* queueStatus = nullptr;
    Label* lyricStatus = nullptr;
    Button* playButton = nullptr;
    Button* backButton = nullptr;
    Button* nextButton = nullptr;
    Button* previousTrackButton = nullptr;
    Button* nextTrackButton = nullptr;
    Button* shuffleButton = nullptr;
    Button* repeatButton = nullptr;
    CadranIcon* placeholder = nullptr;
    Image* image = nullptr;
    Visualizer* visualizer = nullptr;
    Rectangle* timelineFill = nullptr;
    std::array<Label*, 5> lyricLabels{};
    std::vector<LyricLine> lyrics;
    std::ptrdiff_t activeLine = -2;
    Clock::time_point lyricChange{};
    float lyricFade = 0;
    bool synced = false;
    std::string audio;
    Mix_Music* music = nullptr;
    bool opened = false;
    bool mixerStarted = false;
    bool sdlStarted = false;
    Clock::time_point started{};
    double position = 0;
    double duration = 0;
    std::size_t positionFrame = 0;
    int audioFrequency = 0;
    int timelineProgress = -1;
    bool ended = false;
    bool desiredPaused = false;
    std::optional<double> requestedPosition;
    int lastSecond = -1;
    bool lastPlaying = false;
    bool lastEnded = false;
    std::atomic<bool> cancelled{false};
    std::future<std::string> audioJob;
    std::future<TrackExtras> extrasJob;
    jellyfin::Session session;
    std::vector<jellyfin::Item> queue;
    std::vector<std::size_t> order;
    std::size_t current=0,cursor=0;
    bool shuffled=false;
    MusicPlayer::RepeatMode repeat=MusicPlayer::RepeatMode::Off;
    std::mt19937 random{static_cast<std::mt19937::result_type>(Clock::now().time_since_epoch().count())};
};

MusicPlayer::MusicPlayer(const jellyfin::Session& session, const jellyfin::Item& item)
    : MusicPlayer(session,std::vector<jellyfin::Item>{item},0)
{
}

MusicPlayer::MusicPlayer(const jellyfin::Session& session,std::vector<jellyfin::Item> queue,std::size_t initialIndex)
    : aurore::Box(aurore::Axis::COLUMN),player(std::make_unique<Playback>(*this,session,std::move(queue),initialIndex)) {}

MusicPlayer::~MusicPlayer() = default;

void MusicPlayer::tick()
{
    player->tick();
}

void MusicPlayer::stop()
{
    player->stop();
}

void MusicPlayer::wait()
{
    player->wait();
}

void MusicPlayer::setPaused(bool paused) {player->setPaused(paused);}
bool MusicPlayer::seekTo(double seconds) {return player->seekTo(seconds);}
double MusicPlayer::position() const {return player->requestedPosition.value_or(player->elapsed());}
bool MusicPlayer::isPaused() const {return player->desiredPaused;}
bool MusicPlayer::appendTracks(std::vector<jellyfin::Item> tracks, bool playNext) {return player->appendTracks(std::move(tracks), playNext);}
bool MusicPlayer::nextTrack() {return player->moveTrack(1);}
bool MusicPlayer::previousTrack() {return player->moveTrack(-1);}
void MusicPlayer::setShuffle(bool enabled) {player->setShuffle(enabled);}
bool MusicPlayer::shuffle() const {return player->shuffled;}
void MusicPlayer::setRepeatMode(RepeatMode mode) {player->repeat=mode;player->updateQueue();}
MusicPlayer::RepeatMode MusicPlayer::repeatMode() const {return player->repeat;}
std::size_t MusicPlayer::queueIndex() const {return player->current;}
std::size_t MusicPlayer::queueSize() const {return player->queue.size();}
const jellyfin::Item& MusicPlayer::currentTrack() const {return player->queue[player->current];}
