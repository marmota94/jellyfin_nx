// SPDX-License-Identifier: GPL-3.0-or-later
#include "music_player.hpp"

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
        auto& bars = static_cast<Visualizer*>(context)->bars;
        const auto* samples = reinterpret_cast<const Sint16*>(stream);
        const auto frames = static_cast<std::size_t>(size) / (2 * sizeof(Sint16));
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

    bool playing = false;

private:
    static constexpr std::size_t BarCount = 24;
    std::array<std::atomic<int>, BarCount> bars{};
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

Button* addButton(Box* row, const std::string& id, const std::string& text, std::function<void()> click)
{
    auto* button = new Button();
    button->setId(id);
    button->setText(text);
    button->setMinHeight(48);
    button->setMinWidth(90);
    button->setStyle(id == "music-play" ? &BUTTONSTYLE_PRIMARY : &BUTTONSTYLE_BORDERED);
    button->registerClickAction([click = std::move(click)](View*) {
        click();
        return true;
    });
    row->addView(button);
    return button;
}

struct TrackExtras {
    std::vector<LyricLine> lyrics;
    std::string cover;
};

} // namespace

struct MusicPlayer::Playback {
    Playback(MusicPlayer& view, const jellyfin::Session& session, const jellyfin::Item& item)
    {
        view.setGap(16);
        view.setGrow(1);

        auto* content = new Box(Axis::ROW);
        content->setGap(24);
        view.addView(content);

        auto* left = new Box(Axis::COLUMN);
        left->setWidth(306);
        left->setShrink(0);
        left->setGap(12);
        content->addView(left);

        auto* artwork = new Box(Axis::COLUMN);
        artwork->setDimensions(306, 306);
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
        image->setDimensions(306, 306);
        image->setScalingType(ImageScalingType::FIT);
        image->setVisibility(Visibility::GONE);
        artwork->addView(image);

        visualizer = new Visualizer();
        left->addView(visualizer);

        auto* right = new Box(Axis::COLUMN);
        right->setWidth(0);
        right->setGrow(1);
        right->setGap(12);
        content->addView(right);

        auto* title = addLabel(right, item.name, 34);
        title->setSingleLine(true);
        status = addLabel(right, "music/preparing"_i18n, 17, "cadran/text2");
        status->setId("music-status");

        auto* controls = new Box(Axis::ROW);
        controls->setGap(10);
        right->addView(controls);
        playButton = addButton(controls, "music-play", "music/pause"_i18n, [this] { toggle(); });
        addButton(controls, "music-back-10", getStr("music/seek_back", 10), [this] { seek(-10); });
        addButton(controls, "music-next-10", getStr("music/seek_forward", 10), [this] { seek(10); });

        auto* lyricsPanel = new Box(Axis::COLUMN);
        lyricsPanel->setGap(8);
        lyricsPanel->setMinHeight(220);
        lyricsPanel->setPadding(16);
        lyricsPanel->setCornerRadius(14);
        lyricsPanel->setThemeColor("backgroundColor", "cadran/surf");
        right->addView(lyricsPanel);
        lyricStatus = addLabel(lyricsPanel, "music/loading_lyrics"_i18n, 17, "cadran/text2");
        for (std::size_t i = 0; i < lyricLabels.size(); ++i) {
            lyricLabels[i] = addLabel(lyricsPanel, "", i == 1 ? 26 : 19, i == 1 ? "cadran/text" : "cadran/text2");
            lyricLabels[i]->setSingleLine(true);
        }
        lyricLabels[1]->setId("music-current-lyric");

        // shortcut: buffer one bounded MP3 before playing, use streaming decode for longer recordings.
        try {
            audioJob = std::async(std::launch::async, [this, session, item] {
                return jellyfin::audioStream(session, item, cancelled);
            });
        } catch (const std::system_error&) {
            status->setText("music/prepare_failed"_i18n);
        }
        try {
            extrasJob = std::async(std::launch::async, [this, session, item] {
                TrackExtras extras;
                try {
                    extras.lyrics = parseLyrics(jellyfin::lyrics(session, item, &cancelled));
                } catch (const jellyfin::Error&) {
                    // A lyrics request failure must not interrupt playback.
                }
                if (!cancelled.load(std::memory_order_relaxed) && !item.posterTag.empty()) {
                    try {
                        const auto& coverId = item.posterId.empty() ? item.id : item.posterId;
                        extras.cover = jellyfin::poster(session, coverId, item.posterTag, &cancelled);
                    } catch (const jellyfin::Error&) {
                        // A missing cover leaves the placeholder visible.
                    }
                }
                return extras;
            });
        } catch (const std::system_error&) {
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
        audio.clear();
    }

    void stop()
    {
        cancelled.store(true, std::memory_order_relaxed);
        closeAudio();
        visualizer->playing = false;
    }

    void openAudio()
    {
        if (audio.empty())
            throw std::runtime_error("Jellyfin returned no audio.");
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
            throw std::runtime_error("Audio output is unavailable.");
        sdlStarted = true;
        const int codecs = Mix_Init(MIX_INIT_MP3);
        mixerStarted = true;
        if (!(codecs & MIX_INIT_MP3) || Mix_OpenAudio(48000, AUDIO_S16SYS, 2, 2048) != 0)
            throw std::runtime_error("Could not start the MP3 player.");
        opened = true;

        Uint16 format = 0;
        int frequency = 0;
        int channels = 0;
        if (Mix_QuerySpec(&frequency, &format, &channels) && format == AUDIO_S16SYS && channels == 2)
            Mix_SetPostMix(&Visualizer::receive, visualizer);
        auto* source = SDL_RWFromConstMem(audio.data(), static_cast<int>(audio.size()));
        if (source)
            music = Mix_LoadMUS_RW(source, 1);
        if (!music || Mix_PlayMusic(music, 0) != 0)
            throw std::runtime_error("Could not play this track.");
        started = Clock::now();
        visualizer->playing = true;
    }

    double elapsed() const
    {
        return visualizer->playing ? position + std::chrono::duration<double>(Clock::now() - started).count() : position;
    }

    void toggle()
    {
        if (!music)
            return;
        if (ended) {
            if (Mix_PlayMusic(music, 0) != 0) {
                status->setText("music/replay_failed"_i18n);
                return;
            }
            position = 0;
            ended = false;
        } else if (visualizer->playing) {
            position = elapsed();
            Mix_PauseMusic();
            visualizer->playing = false;
            playButton->setText("music/resume"_i18n);
            return;
        } else {
            Mix_ResumeMusic();
        }
        started = Clock::now();
        visualizer->playing = true;
        playButton->setText("music/pause"_i18n);
    }

    void seek(double offset)
    {
        if (!music || ended)
            return;
        const double target = std::max(0.0, elapsed() + offset);
        if (Mix_SetMusicPosition(target) == 0) {
            position = target;
            started = Clock::now();
        }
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
            lyricFade = std::chrono::duration<float>(Clock::now() - lyricChange).count() / 0.22f;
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
                openAudio();
            } catch (const jellyfin::Error& error) {
                status->setText(localizeError(error.what()));
                closeAudio();
            } catch (const std::exception&) {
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
                lyricStatus->setText("music/no_lyrics"_i18n);
            }
        }
        if (music && visualizer->playing && !Mix_PlayingMusic()) {
            position = elapsed();
            visualizer->playing = false;
            ended = true;
            playButton->setText("music/replay"_i18n);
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
            updateLyrics(time);
        }
    }

    Label* status = nullptr;
    Label* lyricStatus = nullptr;
    Button* playButton = nullptr;
    CadranIcon* placeholder = nullptr;
    Image* image = nullptr;
    Visualizer* visualizer = nullptr;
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
    bool ended = false;
    int lastSecond = -1;
    bool lastPlaying = false;
    bool lastEnded = false;
    std::atomic<bool> cancelled{false};
    std::future<std::string> audioJob;
    std::future<TrackExtras> extrasJob;
};

MusicPlayer::MusicPlayer(const jellyfin::Session& session, const jellyfin::Item& item)
    : aurore::Box(aurore::Axis::COLUMN), player(std::make_unique<Playback>(*this, session, item))
{
}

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
