// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_player.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <stdexcept>
#include <utility>

#include <curl/curl.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/stream_cb.h>

namespace {

using namespace aurore;
constexpr char PlayerStream[] = "jellyfinnx://video.mp4";

struct StreamSource {
    std::string url;
    std::string authorization;
    std::atomic_bool stopping = false;
    std::atomic_bool failed = false;
};

class HttpStream {
public:
    explicit HttpStream(StreamSource& source) : source(source) {}

    ~HttpStream()
    {
        if (attached)
            curl_multi_remove_handle(multi, easy);
        if (multi)
            curl_multi_cleanup(multi);
        if (easy)
            curl_easy_cleanup(easy);
        curl_slist_free_all(headers);
    }

    bool attach()
    {
        if (!source.url.starts_with("https://") || source.authorization.empty() ||
            source.authorization.size() > 4096 || source.authorization.find_first_of("\r\n") != std::string::npos)
            return false;

        easy = curl_easy_init();
        multi = curl_multi_init();
        const auto auth = "Authorization: " + source.authorization;
        headers = curl_slist_append(nullptr, auth.c_str());
        if (!easy || !multi || !headers)
            return false;

        // libavformat never sees the credentials or the network URL.
        curl_easy_setopt(easy, CURLOPT_URL, source.url.c_str());
        curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(easy, CURLOPT_PROXY, "");
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "https");
#else
        curl_easy_setopt(easy, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
        curl_easy_setopt(easy, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
#ifdef __SWITCH__
        curl_easy_setopt(easy, CURLOPT_CAINFO, "romfs:/letsencrypt-roots.pem");
#endif
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 20L);
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, this);
        attached = curl_multi_add_handle(multi, easy) == CURLM_OK;
        return attached;
    }

    static int open(void* data, char* uri, mpv_stream_cb_info* info)
    {
        auto& source = *static_cast<StreamSource*>(data);
        if (source.stopping || std::string_view(uri) != PlayerStream)
            return MPV_ERROR_LOADING_FAILED;

        try {
            auto stream = std::make_unique<HttpStream>(source);
            if (!stream->attach())
                return MPV_ERROR_LOADING_FAILED;
            info->cookie = stream.release();
            info->read_fn = [](void* cookie, char* output, uint64_t capacity) -> int64_t {
                return static_cast<HttpStream*>(cookie)->read(output, capacity);
            };
            info->close_fn = [](void* cookie) { delete static_cast<HttpStream*>(cookie); };
            info->cancel_fn = [](void* cookie) { static_cast<HttpStream*>(cookie)->cancelled = true; };
            return 0;
        } catch (const std::exception&) {
            return MPV_ERROR_LOADING_FAILED;
        }
    }

private:
    StreamSource& source;
    CURL* easy = nullptr;
    CURLM* multi = nullptr;
    curl_slist* headers = nullptr;
    bool attached = false;
    bool parked = false;
    bool done = false;
    bool failed = false;
    std::atomic_bool cancelled = false;
    std::array<char, CURL_MAX_WRITE_SIZE> pending{};
    size_t pendingSize = 0;
    size_t offset = 0;

    bool stopping() const { return cancelled || source.stopping; }

    int64_t fail()
    {
        if (!stopping()) {
            failed = true;
            source.failed = true;
        }
        return -1;
    }

    static size_t receive(char* data, size_t size, size_t count, void* context)
    {
        auto& stream = *static_cast<HttpStream*>(context);
        const size_t bytes = size * count;
        long status = 0;
        curl_easy_getinfo(stream.easy, CURLINFO_RESPONSE_CODE, &status);
        if (stream.stopping() || status < 200 || status >= 300 || bytes > stream.pending.size())
            return 0;
        if (stream.offset < stream.pendingSize) {
            stream.parked = true;
            return CURL_WRITEFUNC_PAUSE;
        }
        std::memcpy(stream.pending.data(), data, bytes);
        stream.pendingSize = bytes;
        stream.offset = 0;
        return bytes;
    }

    int64_t read(char* output, uint64_t capacity)
    {
        while (offset == pendingSize && !done && !stopping()) {
            if (std::exchange(parked, false) && curl_easy_pause(easy, CURLPAUSE_CONT) != CURLE_OK)
                return fail();
            if (offset < pendingSize)
                break;

            int running = 0;
            if (curl_multi_perform(multi, &running) != CURLM_OK)
                return fail();
            int remaining = 0;
            while (const auto* message = curl_multi_info_read(multi, &remaining)) {
                if (message->msg != CURLMSG_DONE)
                    continue;
                done = true;
                long status = 0;
                curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
                if (message->data.result != CURLE_OK || status < 200 || status >= 300)
                    fail();
            }
            if (offset == pendingSize && !done && curl_multi_poll(multi, nullptr, 0, 100, nullptr) != CURLM_OK)
                return fail();
        }
        if (stopping() || failed)
            return -1;
        const auto bytes = static_cast<size_t>(std::min<uint64_t>(capacity, pendingSize - offset));
        std::memcpy(output, pending.data() + offset, bytes);
        offset += bytes;
        return bytes;
    }
};

std::string playbackTime(double elapsed)
{
    const auto seconds = static_cast<int>(std::clamp(elapsed, 0.0, 359999.0));
    char clock[16]{};
    if (seconds >= 3600)
        std::snprintf(clock, sizeof(clock), "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else
        std::snprintf(clock, sizeof(clock), "%d:%02d", seconds / 60, seconds % 60);
    return clock;
}

} // namespace

struct VideoPlayer::Playback {
    Playback(VideoPlayer& view, const std::string& url, const std::string& authorization, const std::string& title,
             const std::string& audio, const std::string& subtitles)
        : stream{url, authorization}
    {
        view.setGap(8);

        auto* heading = new Label();
        heading->setFontSize(24);
        heading->setSingleLine(true);
        heading->setText(title);
        view.addView(heading);

        picture = new Image();
        picture->setId("video-image");
        picture->setGrow(1);
        picture->setShrink(1);
        picture->setScalingType(ImageScalingType::FIT);
        picture->setBackgroundColor(nvgRGB(0, 0, 0));
        view.addView(picture);

        auto* controls = new Box(Axis::ROW);
        controls->setAlignItems(AlignItems::CENTER);
        controls->setGap(16);
        view.addView(controls);

        button = new Button();
        button->setId("video-play-pause");
        button->setStyle(&BUTTONSTYLE_PRIMARY);
        button->setMinWidth(110);
        button->setMinHeight(44);
        button->registerClickAction([this](View*) {
            toggle();
            return true;
        });
        controls->addView(button);

        status = new Label();
        status->setId("video-status");
        status->setFontSize(18);
        controls->addView(status);
        showState();

        try {
            initialize(audio, subtitles);
            load();
        } catch (const std::exception&) {
            state = State::Failed;
            showState();
        }
    }

    ~Playback()
    {
        stream.stopping = true;
        if (renderer) {
            mpv_render_context_set_update_callback(renderer, nullptr, nullptr);
            mpv_render_context_free(renderer);
        }
        if (handle)
            mpv_terminate_destroy(handle);
    }

    void tick()
    {
        if (!loaded)
            return;
        for (;;) {
            const auto* event = mpv_wait_event(handle, 0);
            if (event->event_id == MPV_EVENT_NONE)
                break;
            if (event->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                state = paused ? State::Paused : State::Playing;
                showState();
            } else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
                consume(*static_cast<const mpv_event_property*>(event->data));
            } else if (event->event_id == MPV_EVENT_END_FILE) {
                const auto& result = *static_cast<const mpv_event_end_file*>(event->data);
                state = result.reason == MPV_END_FILE_REASON_EOF && !stream.failed ? State::Ended : State::Failed;
                showState();
            } else if (event->event_id == MPV_EVENT_COMMAND_REPLY && event->reply_userdata == 1 && event->error < 0) {
                state = State::Failed;
                showState();
            }
        }
        if (!renderer || !renderPending.exchange(false))
            return;
        if (!(mpv_render_context_update(renderer) & MPV_RENDER_UPDATE_FRAME))
            return;
        drawFrame();
    }

private:
    static constexpr int Width = 640;
    static constexpr int Height = 360;

    enum class State { Opening, Playing, Paused, Ended, Failed };
    State state = State::Opening;
    StreamSource stream;
    mpv_handle* handle = nullptr;
    mpv_render_context* renderer = nullptr;
    std::unique_ptr<unsigned char, decltype(&std::free)> pixels{nullptr, std::free};
    std::atomic_bool renderPending = false;
    Image* picture = nullptr;
    Button* button = nullptr;
    Label* status = nullptr;
    int shownSecond = -1;
    double elapsed = 0;
    bool loaded = false;
    bool paused = false;

    void setOption(const char* key, const char* value)
    {
        if (mpv_set_option_string(handle, key, value) < 0)
            throw std::runtime_error("Could not configure playback");
    }

    void initialize(const std::string& audio, const std::string& subtitles)
    {
        handle = mpv_create();
        pixels.reset(static_cast<unsigned char*>(std::aligned_alloc(64, Width * Height * 4)));
        if (!handle || !pixels)
            throw std::runtime_error("Could not allocate playback");

        setOption("config", "no");
        setOption("terminal", "no");
        setOption("load-scripts", "no");
        setOption("ytdl", "no");
        setOption("autoload-files", "no");
        setOption("sub-auto", "no");
        setOption("audio-file-auto", "no");
        setOption("vo", "libmpv");
#ifdef __SWITCH__
        setOption("ao", "hos");
#else
        setOption("ao", "sdl");
#endif
        setOption("demuxer", "lavf");
        setOption("demuxer-lavf-format", "mp4");
        setOption("demuxer-lavf-o", "enable_drefs=0,use_absolute_path=0");
        setOption("demuxer-max-bytes", "12MiB");
        setOption("demuxer-max-back-bytes", "0");
        setOption("audio-channels", "stereo");
        if (!audio.empty())
            setOption("alang", audio.c_str());
        if (subtitles == "off")
            setOption("sid", "no");
        else if (!subtitles.empty())
            setOption("slang", subtitles.c_str());

        if (mpv_initialize(handle) < 0 || mpv_stream_cb_add_ro(handle, "jellyfinnx", &stream, HttpStream::open) < 0)
            throw std::runtime_error("Could not initialize playback");

        mpv_render_param parameters[]{
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_SW)},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        if (mpv_render_context_create(&renderer, handle, parameters) < 0)
            throw std::runtime_error("Could not initialize the video surface");
        mpv_render_context_set_update_callback(renderer, [](void* data) {
            static_cast<Playback*>(data)->renderPending = true;
        }, this);
        mpv_observe_property(handle, 1, "pause", MPV_FORMAT_FLAG);
        mpv_observe_property(handle, 2, "time-pos", MPV_FORMAT_DOUBLE);
        loaded = true;
    }

    void load()
    {
        state = State::Opening;
        elapsed = 0;
        shownSecond = -1;
        paused = false;
        stream.failed = false;
        picture->clear();
        const char* command[]{"loadfile", PlayerStream, nullptr};
        if (mpv_command_async(handle, 1, command) < 0)
            state = State::Failed;
        showState();
    }

    void toggle()
    {
        if (state == State::Ended || (state == State::Failed && loaded)) {
            load();
        } else if (state == State::Playing || state == State::Paused) {
            const char* command[]{"cycle", "pause", nullptr};
            mpv_command_async(handle, 0, command);
        }
    }

    void consume(const mpv_event_property& property)
    {
        if (!property.data)
            return;
        if (property.format == MPV_FORMAT_FLAG) {
            paused = *static_cast<const int*>(property.data) != 0;
            if (state == State::Playing || state == State::Paused) {
                state = paused ? State::Paused : State::Playing;
                showState();
            }
        } else if (property.format == MPV_FORMAT_DOUBLE) {
            const auto value = *static_cast<const double*>(property.data);
            if (!std::isfinite(value))
                return;
            elapsed = std::clamp(value, 0.0, 359999.0);
            const int second = static_cast<int>(elapsed);
            if (shownSecond != second && (state == State::Playing || state == State::Paused)) {
                shownSecond = second;
                showStatus();
            }
        }
    }

    void showStatus()
    {
        switch (state) {
            case State::Opening: status->setText("video/opening"_i18n); break;
            case State::Ended: status->setText("video/finished"_i18n); break;
            case State::Failed: status->setText("video/error"_i18n); break;
            case State::Playing:
            case State::Paused:
                status->setText(getStr("video/time", state == State::Playing ? "video/playing"_i18n : "video/paused"_i18n,
                                      playbackTime(elapsed)));
                break;
        }
    }

    void showState()
    {
        showStatus();
        button->setState(state == State::Opening || (state == State::Failed && !loaded)
            ? ButtonState::DISABLED : ButtonState::ENABLED);
        const auto text = state == State::Playing ? "video/pause"_i18n
            : state == State::Ended || state == State::Failed ? "video/replay"_i18n : "video/play"_i18n;
        button->setText(text);
    }

    void drawFrame()
    {
        // shortcut: a bounded software surface uploads into deko3d, upgrade to GPU rendering for higher resolutions.
        int dimensions[]{Width, Height};
        size_t stride = Width * 4;
        int waitForTarget = 0;
        mpv_render_param parameters[]{
            {MPV_RENDER_PARAM_SW_SIZE, dimensions},
            {MPV_RENDER_PARAM_SW_FORMAT, const_cast<char*>("rgb0")},
            {MPV_RENDER_PARAM_SW_STRIDE, &stride},
            {MPV_RENDER_PARAM_SW_POINTER, pixels.get()},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &waitForTarget},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        if (mpv_render_context_render(renderer, parameters) < 0)
            return;
        for (size_t alpha = 3; alpha < Width * Height * 4; alpha += 4)
            pixels.get()[alpha] = 255;
        picture->setImageFromRGBA(pixels.get(), Width, Height);
        Application::requestRedraw();
    }
};

VideoPlayer::VideoPlayer(const std::string& url, const std::string& authorization, const std::string& title,
                         const std::string& audio, const std::string& subtitles)
    : Box(Axis::COLUMN), player(std::make_unique<Playback>(*this, url, authorization, title, audio, subtitles))
{
}

VideoPlayer::~VideoPlayer() = default;

void VideoPlayer::tick()
{
    player->tick();
}
