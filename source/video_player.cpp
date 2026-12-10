// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_player.hpp"
#include "diagnostics.hpp"
#include "video_cache.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string_view>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <ass/ass.h>
#include <curl/curl.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/stream_cb.h>

#if defined(__SWITCH__)
#include <switch.h>
#endif
#ifdef JELLYFIN_NX_DEKO_VIDEO
#include "video_deko.hpp"
#endif

namespace {

using namespace aurore;

struct SubtitleStyle {
    int size;
    unsigned alpha;

    SubtitleStyle(int size, int backgroundPercent)
        : size(std::clamp(size, 20, 80)), alpha(std::clamp(backgroundPercent, 0, 100) * 255 / 100) {}
};

struct StreamSource {
    StreamSource(const std::string& url, const std::string& authorization, std::uint64_t generation, bool seekable)
        : url(url), authorization(authorization), seekable(seekable), uri("jellyfinnx://video-" + std::to_string(generation) + ".mp4") {}

    const std::string url;
    const std::string authorization;
    const bool seekable;
    const std::string uri;
    const char* demuxer() const {
        // Jellyfin Direct Play negotiation admits only MP4 and MKV. An empty
        // demuxer-lavf-format is a forced empty format in mpv, not "auto".
        const auto path=std::string_view(url).substr(0,url.find('?'));
        if (authorization.empty() && path.starts_with("sdmc:/switch/jellyfin_nx/downloads/")) {
            const auto dot = path.find_last_of('.');
            auto ext = dot == std::string::npos ? std::string{} : std::string(path.substr(dot+1));
            for (auto& c : ext) if (c >= 'A' && c <= 'Z') c += 'a'-'A';
            if (ext == "mkv" || ext == "mka" || ext == "webm") return "matroska";
            if (ext == "mp3" || ext == "mp2") return "mp3";
            if (ext == "flac") return "flac";
            if (ext == "ogg" || ext == "opus" || ext == "oga" || ext == "ogv") return "ogg";
            if (ext == "wav") return "wav";
            if (ext == "aif" || ext == "aiff") return "aiff";
            if (ext == "avi") return "avi";
            if (ext == "ts" || ext == "mts" || ext == "m2ts") return "mpegts";
            if (ext == "mpeg" || ext == "mpg" || ext == "vob") return "mpeg";
            if (ext == "aac") return "aac";
            if (ext == "ac3") return "ac3";
            if (ext == "eac3") return "eac3";
            if (ext == "asf" || ext == "wmv" || ext == "wma") return "asf";
            if (ext == "rm" || ext == "rmvb") return "rm";
            if (ext == "ape") return "ape";
            if (ext == "wv") return "wv";
            if (ext == "flv") return "flv";
            return "mov";
        }
        return seekable && path.ends_with(".mkv") ? "matroska" : "mp4";
    }
    std::atomic_bool stopping = false;
    std::atomic_bool failed = false;
};

struct StreamSlot {
    std::mutex mutex;
    std::shared_ptr<StreamSource> current;
};

class HttpStream {
public:
    explicit HttpStream(std::shared_ptr<StreamSource> source)
        : sourceOwner(std::move(source)), source(*sourceOwner) {}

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
            source.authorization.size() > 4096 || source.authorization.find_first_of("\r\n") != std::string::npos) {
            diagnostics::log("video", "stream_config_rejected");
            return false;
        }

        easy = curl_easy_init();
        multi = curl_multi_init();
        const auto auth = "Authorization: " + source.authorization;
        headers = curl_slist_append(nullptr, auth.c_str());
        if (!easy || !multi || !headers) {
            diagnostics::log("video", "stream_allocation_failed");
            return false;
        }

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
        if (source.seekable) {
            curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, receiveHeader);
            curl_easy_setopt(easy, CURLOPT_HEADERDATA, this);
        }
        return start(0);
    }

    bool start(std::int64_t position)
    {
        if (attached) {
            curl_multi_remove_handle(multi, easy);
            attached = false;
        }
        pendingSize = offset = 0;
        parked = done = validRange = false;
        requested = cursor = position;
        if (source.seekable) {
            const auto range = std::to_string(position) + "-";
            curl_easy_setopt(easy, CURLOPT_RANGE, range.c_str());
        }
        const auto result = curl_multi_add_handle(multi, easy);
        attached = result == CURLM_OK;
        if (!attached)
            diagnostics::log("video", "curl_attach_failed", result);
        return attached;
    }

    static int open(void* data, char* uri, mpv_stream_cb_info* info)
    {
        try {
            auto& slot = *static_cast<StreamSlot*>(data);
            std::shared_ptr<StreamSource> source;
            {
                std::lock_guard lock(slot.mutex);
                source = slot.current;
            }
            if (!source || source->stopping || source->uri != uri)
                return MPV_ERROR_LOADING_FAILED;

            auto stream = std::make_unique<HttpStream>(std::move(source));
            if (!stream->attach())
                return MPV_ERROR_LOADING_FAILED;
            if (stream->source.seekable) {
                char unused;
                if (stream->read(&unused, 0) < 0 || !stream->validRange || stream->total <= 0)
                    return MPV_ERROR_LOADING_FAILED;
                info->size_fn = [](void* cookie) -> int64_t { return static_cast<HttpStream*>(cookie)->total; };
                info->seek_fn = [](void* cookie, int64_t position) -> int64_t {
                    return static_cast<HttpStream*>(cookie)->seek(position);
                };
            }
            info->cookie = stream.release();
            info->read_fn = [](void* cookie, char* output, uint64_t capacity) -> int64_t {
                return static_cast<HttpStream*>(cookie)->read(output, capacity);
            };
            info->close_fn = [](void* cookie) { delete static_cast<HttpStream*>(cookie); };
            info->cancel_fn = [](void* cookie) { static_cast<HttpStream*>(cookie)->cancelled = true; };
            return 0;
        } catch (const std::exception&) {
            diagnostics::log("video", "stream_open_failed");
            return MPV_ERROR_LOADING_FAILED;
        }
    }

private:
    std::shared_ptr<StreamSource> sourceOwner;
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
    std::int64_t requested = 0;
    std::int64_t cursor = 0;
    std::int64_t total = 0;
    bool validRange = false;

    int64_t seek(int64_t position)
    {
        if (position < 0 || position > total || stopping() || failed)
            return -1;
        if (position == cursor)
            return position;
        if (position == total) {
            pendingSize = offset = 0;
            done = true;
            return cursor = position;
        }
        try {
            if (start(position))
                return position;
        } catch (const std::exception&) {
        }
        return fail("range_restart_failed", 0);
    }

    static size_t receiveHeader(char* data, size_t size, size_t count, void* context)
    {
        auto& stream = *static_cast<HttpStream*>(context);
        const std::string_view line(data, size * count);
        if (line.starts_with("HTTP/"))
            stream.validRange = false;
        constexpr std::string_view name = "content-range:";
        if (line.size() < name.size() || !std::ranges::equal(line.substr(0, name.size()), name,
                [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b; }))
            return line.size();
        auto value = line.substr(name.size());
        const auto begin = value.find_first_not_of(" \t");
        if (begin == std::string_view::npos)
            return 0;
        value.remove_prefix(begin);
        if (!value.starts_with("bytes "))
            return 0;
        value.remove_prefix(6);
        const auto parse = [&value](std::int64_t& number, char delimiter) {
            const auto* end = value.data() + value.size();
            const auto [ptr, error] = std::from_chars(value.data(), end, number);
            if (error != std::errc{} || ptr == end || *ptr != delimiter || number < 0)
                return false;
            value.remove_prefix(static_cast<size_t>(ptr - value.data()) + 1);
            return true;
        };
        std::int64_t first, last, total;
        if (!parse(first, '-') || !parse(last, '/') || !parse(total, '\r') || value != "\n" ||
            first != stream.requested || first > last || last != total - 1 ||
            (stream.total != 0 && stream.total != total))
            return 0;
        stream.total = total;
        stream.validRange = true;
        return line.size();
    }

    bool stopping() const { return cancelled || source.stopping; }

    int64_t fail(const char* event, long code)
    {
        if (!failed && !stopping()) {
            diagnostics::log("video", event, code);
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
        if (stream.stopping() || status < 200 || status >= 300 || bytes > stream.pending.size() ||
            (stream.source.seekable && (status != 206 || !stream.validRange ||
                bytes > static_cast<uint64_t>(stream.total - stream.cursor))))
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
            if (std::exchange(parked, false)) {
                if (const auto result = curl_easy_pause(easy, CURLPAUSE_CONT); result != CURLE_OK)
                    return fail("curl_unpause_failed", result);
            }
            if (offset < pendingSize)
                break;

            int running = 0;
            if (const auto result = curl_multi_perform(multi, &running); result != CURLM_OK)
                return fail("curl_transfer_failed", result);
            int remaining = 0;
            while (const auto* message = curl_multi_info_read(multi, &remaining)) {
                if (message->msg != CURLMSG_DONE)
                    continue;
                done = true;
                long status = 0;
                curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
                if (status && (status < 200 || status >= 300))
                    fail("http_error", status);
                else if (message->data.result != CURLE_OK || !status ||
                         (source.seekable && (status != 206 || !validRange ||
                             cursor + static_cast<int64_t>(pendingSize - offset) != total)))
                    fail("curl_request_failed", message->data.result);
            }
            if (offset == pendingSize && !done) {
                if (const auto result = curl_multi_poll(multi, nullptr, 0, 100, nullptr); result != CURLM_OK)
                    return fail("curl_poll_failed", result);
            }
        }
        if (stopping() || failed)
            return -1;
        const auto bytes = static_cast<size_t>(std::min<uint64_t>(capacity, pendingSize - offset));
        std::memcpy(output, pending.data() + offset, bytes);
        offset += bytes;
        cursor += bytes;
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

void setControlIcon(Button* button, const char* glyph, const std::string& label)
{
    auto* symbol = static_cast<Label*>(button->getView("aurore/button/label"));
    symbol->setFont(Application::getFont(FONT_MATERIAL_ICONS));
    symbol->setFontSize(28);
    button->setText(glyph);
    button->setAccessibilityLabel(label);
    button->updateActionHint(BUTTON_A, label);
}

class PlaybackGraph : public View {
public:
    PlaybackGraph(NVGcolor color, double minimumScale) : color(color), minimumScale(minimumScale)
    {
        setMinWidth(340);
        setHeight(42);
    }

    void append(std::optional<double> sample, std::size_t elapsedSeconds)
    {
        const auto count = std::min(elapsedSeconds, samples.size());
        std::shift_left(samples.begin(), samples.end(), count);
        std::fill(samples.end() - count, samples.end(), std::nullopt);
        samples.back() = sample;
    }

    void clear() { samples = {}; }
    std::optional<double> latest() const { return samples.back(); }

    double scale() const
    {
        double maximum = minimumScale;
        for (const auto sample : samples)
            maximum = std::max(maximum, sample.value_or(0));
        return std::ceil(maximum);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, Style, FrameContext*) override
    {
        const float spacing = width / samples.size();
        const double maximum = scale();
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 4);
        nvgFillColor(vg, a(nvgRGBA(255, 255, 255, 22)));
        nvgFill(vg);
        nvgBeginPath(vg);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            if (!samples[i])
                continue;
            const float bar = 2 + static_cast<float>(*samples[i] / maximum) * (height - 6);
            nvgRoundedRect(vg, x + (i + 0.2f) * spacing, y + height - 2 - bar, spacing * 0.6f, bar, 1);
        }
        nvgFillColor(vg, a(color));
        nvgFill(vg);
    }

private:
    std::array<std::optional<double>, 30> samples{};
    NVGcolor color;
    double minimumScale;
};

// Keep the cache band above the progress bar so cached video behind the
// playhead remains visible. Box retains the existing focus/scrub behavior.
class PlaybackTimeline : public Box {
public:
    void update(double duration, double playhead, const std::vector<video_cache::Range>& ranges)
    {
        if (this->duration == duration && this->playhead == playhead && this->ranges == ranges)
            return;
        this->duration = duration;
        this->playhead = playhead;
        this->ranges = ranges;
        Application::requestRedraw();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, Style style, FrameContext* ctx) override
    {
        Box::draw(vg, x, y, width, height, style, ctx);
        if (duration <= 0)
            return;
        const auto at = [this, width](double seconds) {
            return width * static_cast<float>(std::clamp(seconds / duration, 0.0, 1.0));
        };
        nvgBeginPath(vg);
        for (const auto& range : ranges)
            nvgRect(vg, x + at(range.start), y, at(range.end) - at(range.start), height * 0.5f);
        nvgFillColor(vg, a(nvgRGB(99, 225, 208)));
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgRect(vg, x, y + height * 0.65f, at(playhead), height * 0.35f);
        nvgFillColor(vg, a(Application::getTheme().getColor("aurore/highlight/color1")));
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgRect(vg, x + std::clamp(at(playhead) - 1, 0.0f, std::max(0.0f, width - 2)), y, 2, height);
        nvgFillColor(vg, a(nvgRGB(255, 255, 255)));
        nvgFill(vg);
    }

private:
    double duration = 0, playhead = 0;
    std::vector<video_cache::Range> ranges;
};

} // namespace

bool renderSubtitlePreview(aurore::Image& view, const std::string& text, int size, int backgroundPercent)
{
    const SubtitleStyle style(size, backgroundPercent);
    constexpr int width = 640, videoHeight = 720, previewHeight = 116;
    const std::unique_ptr<ASS_Library, decltype(&ass_library_done)> library(ass_library_init(), ass_library_done);
    if (!library)
        return false;

#ifdef __SWITCH__
    // Aurore holds the shared-font service open. devkitPro's mpv uses this same font.
    constexpr auto font = "nintendo_udsg-r_std_003";
    PlFontData data{};
    if (R_FAILED(plGetSharedFontByType(&data, PlSharedFontType_Standard)))
        return false;
    ass_add_font(library.get(), font, static_cast<const char*>(data.address), data.size);
#else
    constexpr auto font = "sans-serif";
#endif
    const std::unique_ptr<ASS_Renderer, decltype(&ass_renderer_done)> renderer(
        ass_renderer_init(library.get()), ass_renderer_done);
    if (!renderer)
        return false;
    ass_set_fonts(renderer.get(), nullptr, font, ASS_FONTPROVIDER_AUTODETECT, nullptr, 1);
    ass_set_frame_size(renderer.get(), width, videoHeight);

    // Use FFmpeg's 288-unit SRT script height, as mpv does for plain-text tracks.
    constexpr int scriptHeight = 288;
    constexpr double scriptScale = double(scriptHeight) / videoHeight;
    auto script = std::format(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: {}\nPlayResY: {}\n"
        "ScaledBorderAndShadow: yes\nYCbCr Matrix: None\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
        "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, "
        "Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,{},{},&H00FFFFFF,&H00FFFFFF,&H00000000,&H{:02X}000000,"
        "0,0,0,0,100,100,0,0,{},{:.2f},0,2,7,7,8,1\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:01.00,Default,,0,0,0,,{}\n",
        width * scriptHeight / videoHeight, scriptHeight, font, style.size * scriptScale,
        255 - style.alpha, style.alpha ? 4 : 1, 3 * scriptScale, text);
    const std::unique_ptr<ASS_Track, decltype(&ass_free_track)> track(
        ass_read_memory(library.get(), script.data(), script.size(), nullptr), ass_free_track);
    if (!track)
        return false;

    const auto* layer = ass_render_frame(renderer.get(), track.get(), 0, nullptr);
    if (!layer)
        return false;
    std::vector<unsigned char> pixels(width * previewHeight * 4);
    for (; layer; layer = layer->next) {
        const int top = layer->dst_y - (videoHeight - previewHeight);
        const int opacity = 255 - (layer->color & 0xff);
        for (int y = std::max(0, -top); y < std::min(layer->h, previewHeight - top); ++y) {
            for (int x = std::max(0, -layer->dst_x); x < std::min(layer->w, width - layer->dst_x); ++x) {
                const int alpha = (layer->bitmap[y * layer->stride + x] * opacity + 127) / 255;
                auto* pixel = &pixels[((top + y) * width + layer->dst_x + x) * 4];
                for (int channel = 0; channel < 3; ++channel) {
                    const int color = (layer->color >> (24 - 8 * channel)) & 0xff;
                    pixel[channel] = (color * alpha + pixel[channel] * (255 - alpha) + 127) / 255;
                }
                pixel[3] = alpha + (pixel[3] * (255 - alpha) + 127) / 255;
            }
        }
    }
    const int texture = nvgCreateImageRGBA(Application::getNVGContext(), width, previewHeight,
                                           NVG_IMAGE_PREMULTIPLIED, pixels.data());
    if (!texture)
        return false;
    view.setHeight(previewHeight);
    view.setWidthPercentage(100);
    view.setMaxWidth(width);
    view.innerSetImage(texture);
    view.setFreeTexture(true);
    return true;
}

struct VideoPlayer::Playback {
    Playback(VideoPlayer& view, const std::string& url, const std::string& authorization, const std::string& title,
             const std::string& audio, const std::string& subtitles, double startSeconds, double durationSeconds,
             std::function<void(VideoSetting)> selectSetting, bool startPaused, bool hasNextEpisode, bool seekable, std::function<void(double)> scrub)
        : view(view), selectSetting(std::move(selectSetting)), scrub(std::move(scrub)), duration(durationSeconds)
    {
        view.setId("video-player");
        view.setHideHighlight(true);
        view.setBackgroundColor(nvgRGB(0, 0, 0));
        picture = new Image();
        picture->setId("video-image");
        picture->setGrow(1);
        picture->setShrink(1);
        picture->setScalingType(ImageScalingType::FIT);
        picture->setClipsToBounds(false);
        picture->setBackgroundColor(nvgRGB(0, 0, 0));
        picture->addGestureRecognizer(new TapGestureRecognizer([this](TapGestureStatus tap, Sound*) {
            if (tap.state == GestureState::END)
                showControls();
        }));
        view.addView(picture);
        seekPreview = new Image();
        seekPreview->setDimensions(240,135);
        seekPreview->setPositionType(PositionType::ABSOLUTE);
        seekPreview->setPositionBottom(180);
        seekPreview->setPositionLeft(28);
        seekPreview->setScalingType(ImageScalingType::FIT);
        seekPreview->setVisibility(Visibility::GONE);
        view.addView(seekPreview);

        if (hasNextEpisode) {
            nextPrompt = new Box(Axis::ROW);
            nextPrompt->setId("video-next-prompt");
            nextPrompt->setPadding(8, 14, 8, 14);
            auto* promptText = new Label();
            promptText->setText("video/next_episode_short"_i18n);
            promptText->setFontSize(19);
            promptText->setTextColor(nvgRGB(255, 255, 255));
            nextPrompt->addView(promptText);
            nextPrompt->setBackgroundColor(nvgRGBA(0, 0, 0, 210));
            nextPrompt->setCornerRadius(6);
            nextPrompt->setPositionType(PositionType::ABSOLUTE);
            nextPrompt->setPositionTop(20);
            nextPrompt->setPositionRight(28);
            nextPrompt->setVisibility(Visibility::GONE);
            view.addView(nextPrompt);
        }

        overlay = new Box(Axis::COLUMN);
        overlay->setId("video-overlay");
        overlay->setAccessibilityLabel("video/controls"_i18n);
        overlay->setPositionType(PositionType::ABSOLUTE);
        overlay->setPositionBottom(0);
        overlay->setPositionLeft(0);
        overlay->setPositionRight(0);
        overlay->setPadding(32, 28, 22, 28);
        overlay->setGap(12);
        overlay->setBackgroundLinearGradient(nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 242));
        view.addView(overlay);

        auto* information = new Box(Axis::ROW);
        information->setAlignItems(AlignItems::CENTER);
        information->setGap(16);
        overlay->addView(information);

        auto* heading = new Label();
        heading->setFontSize(27);
        heading->setSingleLine(true);
        heading->setTextColor(nvgRGB(255, 255, 255));
        heading->setText(title);
        heading->setGrow(1);
        heading->setShrink(1);
        information->addView(heading);

        status = new Label();
        status->setId("video-status");
        status->setFontSize(18);
        status->setTextColor(nvgRGB(255, 255, 255));
        status->setSingleLine(true);
        status->setMaxWidthPercentage(55);
        status->setShrink(1);
        information->addView(status);

        playbackMode = new Label();
        playbackMode->setId("video-playback-mode");
        playbackMode->setFontSize(15);
        playbackMode->setTextColor(nvgRGB(255, 255, 255));
        overlay->addView(playbackMode);

        progressTrack = new PlaybackTimeline();
        progressTrack->setId("video-timeline");
        if (this->scrub) {
            progressTrack->setFocusable(true);
            progressTrack->setAccessibilityLabel("video/scrub"_i18n);
            progressTrack->registerClickAction([this](View*) {
                if (scrubPosition && canSeek()) {
                    const auto position = *std::exchange(scrubPosition, std::nullopt);
                    this->scrub(position);
                    showStatus();
                }
                return true;
            });
            for (const auto direction : {BUTTON_NAV_LEFT, BUTTON_NAV_RIGHT}) {
                progressTrack->registerAction("", direction, [this, direction](View*) {
                    if (!canSeek() || duration <= 0)
                        return false;
                    showControls();
                    const double delta = direction == BUTTON_NAV_LEFT ? -10 : 10;
                    scrubPosition = std::clamp(scrubPosition.value_or(position()) + delta,
                        0.0, std::max(0.0, duration - 1));
                    showStatus();
                    return true;
                }, true);
            }
        }
        progressTrack->setHeight(8);
        progressTrack->setBackgroundColor(nvgRGBA(255, 255, 255, 82));
        progressTrack->setCornerRadius(2);
        overlay->addView(progressTrack);

        auto* controls = new Box(Axis::ROW);
        controls->setAlignItems(AlignItems::CENTER);
        controls->setGap(8);
        overlay->addView(controls);

        button = new Button();
        button->setId("video-play-pause");
        button->setStyle(&BUTTONSTYLE_PRIMARY);
        button->setDimensions(56, 52);
        button->setShrink(0);
        button->setPadding(0);
        button->registerClickAction([this](View*) {
            showControls();
            toggle();
            return true;
        });
        controls->addView(button);

        if (this->selectSetting) {
            seekBack = control(controls, "video-seek-back", "\uE020", "video/seek_back"_i18n, VideoSetting::SeekBack);
            seekForward = control(controls, "video-seek-forward", "\uE01F", "video/seek_forward"_i18n, VideoSetting::SeekForward);
            view.registerAction("", BUTTON_LB, [this](View*) { return seek(VideoSetting::SeekBack); }, true);
            view.registerAction("", BUTTON_RB, [this](View*) { return seek(VideoSetting::SeekForward); }, true);
        }

        if (this->selectSetting) {
            if (hasNextEpisode) {
                nextEpisode = control(controls, "video-next-episode", "\uE044", "video/next_episode"_i18n,
                                      VideoSetting::NextEpisode);
                view.registerAction("video/next_episode"_i18n, BUTTON_RT, [this](View*) {
                    showControls();
                    this->selectSetting(VideoSetting::NextEpisode);
                    return true;
                }, true);
            }
            auto* spacer = new Box();
            spacer->setGrow(1);
            controls->addView(spacer);
            streamControls = {
                control(controls, "video-audio", "\uE310", "app/audio"_i18n, VideoSetting::Audio),
                control(controls, "video-subtitles", "\uE01C", "app/subtitles"_i18n, VideoSetting::Subtitles),
                control(controls, "video-chapters", "\uE03B", "video/chapters"_i18n, VideoSetting::Chapters),
                control(controls, "video-subtitle-delay", "\uE192", "video/subtitle_delay"_i18n, VideoSetting::SubtitleDelay),
                control(controls, "video-skip-segment", "\uE044", "video/skip_segment"_i18n, VideoSetting::SkipSegment),
                control(controls, "video-quality", "\uE429", "video/quality"_i18n, VideoSetting::Quality),
            };
        }

        debugPanel = new Box(Axis::COLUMN);
        debugPanel->setId("video-debug");
        debugPanel->setPositionType(PositionType::ABSOLUTE);
        debugPanel->setPositionTop(24);
        debugPanel->setPositionLeft(24);
        debugPanel->setPadding(12);
        debugPanel->setGap(4);
        debugPanel->setCornerRadius(8);
        debugPanel->setBackgroundColor(nvgRGBA(0, 0, 0, 225));
        for (auto*& line : debugLines) {
            line = new Label();
            line->setFontSize(17);
            line->setTextColor(nvgRGB(255, 255, 255));
            debugPanel->addView(line);
        }
        debugLines.back()->setId("video-debug-status");
        auto* graphHeading = new Label();
        graphHeading->setFontSize(16);
        graphHeading->setTextColor(nvgRGB(255, 255, 255));
        graphHeading->setText("video/debug_history"_i18n);
        debugPanel->addView(graphHeading);
        for (auto*& label : graphLabels) {
            label = new Label();
            label->setFontSize(16);
            label->setTextColor(nvgRGB(255, 255, 255));
        }
        bufferGraph = new PlaybackGraph(nvgRGB(99, 225, 208), 1);
        syncGraph = new PlaybackGraph(nvgRGB(255, 192, 111), 50);
        debugPanel->addView(graphLabels[0]);
        debugPanel->addView(bufferGraph);
        debugPanel->addView(graphLabels[1]);
        debugPanel->addView(syncGraph);
        debugPanel->setVisibility(Visibility::GONE);
        view.addView(debugPanel);

        const auto toggleDebug = [this](View*) {
            const bool show = debugPanel->getVisibility() != Visibility::VISIBLE;
            debugPanel->setVisibility(show ? Visibility::VISIBLE : Visibility::GONE);
            if (show)
                updateDebugPanel();
            Application::requestRedraw();
            return true;
        };
        auto* info = new Button();
        info->setId("video-debug-toggle");
        info->setDimensions(56, 52);
        info->setShrink(0);
        info->setPadding(0);
        setControlIcon(info, "\uE88E", "video/debug_title"_i18n);
        info->registerClickAction(toggleDebug);
        controls->addView(info);
        view.registerAction("video/debug_title"_i18n, BUTTON_Y, toggleDebug, true);

        view.registerAction("", BUTTON_X, [this](View*) {
            if (!overlay->isHidden() && canAutoHide())
                hideControls();
            else
                showControls();
            return true;
        }, true);
        view.registerAction("", BUTTON_A, [this](View*) {
            showControls();
            toggle();
            return true;
        }, true);
        for (const auto key : {BUTTON_NAV_UP, BUTTON_NAV_DOWN, BUTTON_NAV_LEFT, BUTTON_NAV_RIGHT}) {
            view.registerAction("", key, [this](View*) {
                const bool hidden = overlay->isHidden();
                showControls();
                return hidden;
            }, true);
        }
        showState();

        try {
            initialize(audio, subtitles);
            if (!load(url, authorization, startSeconds, startPaused, seekable)) {
                state = State::Failed;
                showState();
            }
        } catch (const std::exception& error) {
            diagnostics::log("video", "setup_failed");
            setupError = error.what();
            state = State::Failed;
            showState();
        }
    }

    ~Playback() { stop(); }

    void stop()
    {
        inhibitScreenDimming(false);
        logPerformance(true);
        loaded = false;
        if (streams.current)
            streams.current->stopping = true;
        if (auto* context = std::exchange(renderer, nullptr)) {
            mpv_render_context_set_update_callback(context, nullptr, nullptr);
            mpv_render_context_free(context);
        }
#ifdef JELLYFIN_NX_DEKO_VIDEO
        deko.reset();
#endif
        if (auto* instance = std::exchange(handle, nullptr)) {
            mpv_terminate_destroy(instance);
            diagnostics::log("video", "stopped");
        }
    }

    double position() const { return startSeconds + elapsed; }
    bool isPaused() const { return paused; }
    bool isPlaying() const { return loaded && canSeek(); }
    bool isEnded() const { return loaded && state == State::Ended; }
    bool isFailed() const { return state == State::Failed; }

    bool seekTo(double seconds)
    {
        if (!isPlaying() || !std::isfinite(seconds) || seconds < startSeconds)
            return false;
        // Refresh on demand, including while paused: the byte budget can prune
        // a range between the timeline's periodic updates and this command.
        refreshCache();
        const bool cached = video_cache::contains(video_cache::window(cacheRanges, position(), duration), seconds);
        if (!cached && !streams.current->seekable)
            return false;
        if (!cached) {
            int seekable = 0;
            if (mpv_get_property(handle, "seekable", MPV_FORMAT_FLAG, &seekable) < 0 || !seekable)
                return false;
        }
        // Native Direct Play uses the full media clock; a progressive stream
        // uses a clock relative to its last server-side start position.
        const auto target = std::to_string(seconds - startSeconds);
        const char* command[]{"seek", target.c_str(), "absolute+exact", nullptr};
        const int result = mpv_command_async(handle, 0, command);
        if (result < 0)
            diagnostics::log("video", "native_seek_failed", result);
        else
            diagnostics::log("video", cached ? "cached_seek" : "native_seek");
        return result >= 0;
    }

    void refreshCache()
    {
        cacheRanges.clear();
        if (!handle || awaitingStart || !isPlaying())
            return;
        mpv_node cache{};
        if (mpv_get_property(handle, "demuxer-cache-state", MPV_FORMAT_NODE, &cache) >= 0) {
            // Exact seeks with delayed audio/subtitles can require earlier
            // packets. Only advertise targets whose preroll is cached too.
            double preroll = 0;
            for (const auto* property : {"audio-delay", "sub-delay"}) {
                double delay = 0;
                if (mpv_get_property(handle, property, MPV_FORMAT_DOUBLE, &delay) >= 0 && std::isfinite(delay))
                    preroll = std::max(preroll, delay);
            }
            cacheRanges = video_cache::readRanges(cache, startSeconds, preroll);
            mpv_free_node_contents(&cache);
        }
    }

    void updateTimeline()
    {
        progressTrack->update(duration, scrubPosition.value_or(position()),
            video_cache::window(cacheRanges, position(), duration));
    }

    bool setExternalSubtitle(const std::string& srt)
    {
        if (!isPlaying() || srt.empty() || srt.size() > 1024 * 1024 || srt.find('\0') != std::string::npos)
            return false;

        // The server sends absolute timestamps. The progressive video clock starts at the seek position.
        double delay = userSubtitleDelay - startSeconds;
        if (mpv_set_property_string(handle, "demuxer-lavf-format", "srt") < 0)
            return false;
        const auto source = "memory://" + srt;
        const char* args[]{"sub-add", source.c_str(), "select", nullptr};
        const int result = mpv_command(handle, args);
        mpv_set_property_string(handle, "demuxer-lavf-format", streams.current->demuxer());
        if (result < 0) {
            diagnostics::log("video", "external_subtitle_failed", result);
            return false;
        }

        std::int64_t selected = -1;
        if (mpv_get_property(handle, "sid", MPV_FORMAT_INT64, &selected) < 0 || selected < 0)
            return false;
        if (selected != externalSubtitleId)
            removeExternalSubtitle();
        externalSubtitleId = selected;
        mpv_set_property(handle, "sub-delay", MPV_FORMAT_DOUBLE, &delay);
        diagnostics::log("video", "external_subtitle_loaded");
        return true;
    }

    std::optional<double> previewPosition() const { return scrubPosition; }
    Image* previewImage() { return seekPreview; }

    void setSubtitleDelay(double seconds)
    {
        userSubtitleDelay = std::isfinite(seconds) ? std::clamp(seconds, -60.0, 60.0) : 0;
        double delay = userSubtitleDelay - (externalSubtitleId >= 0 ? startSeconds : 0);
        if (handle) mpv_set_property(handle, "sub-delay", MPV_FORMAT_DOUBLE, &delay);
    }

    void setPaused(bool value)
    {
        int flag = value;
        if (handle) mpv_set_property(handle, "pause", MPV_FORMAT_FLAG, &flag);
    }

    bool clearExternalSubtitle()
    {
        if (!isPlaying() || mpv_set_property_string(handle, "sid", "no") < 0)
            return false;
        removeExternalSubtitle();
        return true;
    }

    void removeExternalSubtitle()
    {
        if (externalSubtitleId < 0)
            return;
        const auto id = std::to_string(std::exchange(externalSubtitleId, -1));
        const char* args[]{"sub-remove", id.c_str(), nullptr};
        mpv_command(handle, args);
        double delay = userSubtitleDelay;
        mpv_set_property(handle, "sub-delay", MPV_FORMAT_DOUBLE, &delay);
    }

    bool selectTrack(bool subtitles, int streamIndex)
    {
        if (!isPlaying() || !streams.current->seekable)
            return false;
        const auto* property = subtitles ? "sid" : "aid";
        if (subtitles && streamIndex < 0)
            return clearExternalSubtitle();
        const auto id = trackValue(subtitles, streamIndex);
        if (id < 0 || mpv_set_property_string(handle, property, std::to_string(id).c_str()) < 0)
            return false;
        if (subtitles)
            removeExternalSubtitle();
        return true;
    }

    std::vector<std::pair<int,std::string>> tracks(bool subtitles) const
    {
        std::vector<std::pair<int,std::string>> result;
        if (!handle) return result;
        std::int64_t count = 0;
        mpv_get_property(handle,"track-list/count",MPV_FORMAT_INT64,&count);
        const auto text = [&](const std::string& key) {
            char* raw = mpv_get_property_string(handle,key.c_str());
            std::string value = raw ? raw : ""; mpv_free(raw); return value;
        };
        for (int i=0;i<std::min<std::int64_t>(count,128);++i) {
            const auto base = "track-list/"+std::to_string(i)+"/";
            if (text(base+"type") != (subtitles ? "sub" : "audio")) continue;
            std::int64_t index=-1;
            if (mpv_get_property(handle,(base+"ff-index").c_str(),MPV_FORMAT_INT64,&index)<0 || index<0 || index>4096) continue;
            auto name = text(base+"title"); const auto lang=text(base+"lang");
            if (name.empty()) name=text(base+"codec");
            if (!lang.empty()) name += " ("+lang+")";
            result.emplace_back(index,name.empty()?std::to_string(index):name);
        }
        return result;
    }

    int activeTrack(bool subtitles) const
    {
        if (!isPlaying() || !streams.current->seekable)
            return -1;
        return trackValue(subtitles, -1);
    }

    void setSubtitleStyle(int size, int backgroundPercent)
    {
        if (!handle)
            return;
        const SubtitleStyle style(size, backgroundPercent);
        const auto fontSize = std::to_string(style.size);
        char color[10];
        std::snprintf(color, sizeof(color), "#%02X000000", style.alpha);
        mpv_set_property_string(handle, "sub-font-size", fontSize.c_str());
        mpv_set_property_string(handle, "sub-back-color", color);
        mpv_set_property_string(handle, "sub-border-style", style.alpha ? "background-box" : "outline-and-shadow");
    }

    std::string streamResolution() const
    {
        if (!handle)
            return {};
        std::int64_t width = 0, height = 0;
        if (mpv_get_property(handle, "video-params/w", MPV_FORMAT_INT64, &width) < 0 ||
            mpv_get_property(handle, "video-params/h", MPV_FORMAT_INT64, &height) < 0 || width <= 0 || height <= 0)
            return {};
        return std::to_string(width) + "×" + std::to_string(height);
    }

    bool reload(const std::string& url, const std::string& authorization, double position, bool pause, bool seekable)
    {
        if (!loaded || state == State::Opening)
            return false;
        try {
            return load(url, authorization, position, pause, seekable);
        } catch (const std::bad_alloc&) {
            diagnostics::log("video", "stream_allocation_failed");
            return false;
        }
    }

    std::pair<int, int> audioTrackCounts() const
    {
        std::int64_t count = 0;
        int audioTracks = 0;
        int selectedTracks = 0;
        if (mpv_get_property(handle, "track-list/count", MPV_FORMAT_INT64, &count) >= 0) {
            for (std::int64_t index = 0; index < count; ++index) {
                const auto prefix = "track-list/" + std::to_string(index);
                char* type = mpv_get_property_string(handle, (prefix + "/type").c_str());
                const bool audio = type && std::string_view(type) == "audio";
                mpv_free(type);
                if (!audio)
                    continue;
                ++audioTracks;
                int selected = 0;
                if (mpv_get_property(handle, (prefix + "/selected").c_str(), MPV_FORMAT_FLAG, &selected) >= 0 && selected)
                    ++selectedTracks;
            }
        }
        return {audioTracks, selectedTracks};
    }

    using Clock = std::chrono::steady_clock;

    bool sampleDebugGraphs(Clock::time_point now)
    {
        if (debugSampled == Clock::time_point{})
            debugSampled = now - std::chrono::seconds(1);
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - debugSampled);
        if (elapsed.count() < 1)
            return false;
        debugSampled += elapsed;
        const auto read = [this](const char* property, double multiplier) -> std::optional<double> {
            double value = 0;
            if (state == State::Playing && mpv_get_property(handle, property, MPV_FORMAT_DOUBLE, &value) >= 0 &&
                std::isfinite(value) && std::abs(value * multiplier) <= 1'000'000'000)
                return std::abs(value * multiplier);
            return std::nullopt;
        };
        bufferGraph->append(read("demuxer-cache-duration", 1), elapsed.count());
        syncGraph->append(read("avsync", 1000), elapsed.count());
        return true;
    }

    void updateDebugPanel()
    {
        debugLines[5]->setText(status->getFullText());
        const auto latest = [](const PlaybackGraph& graph) {
            const auto sample = graph.latest();
            return sample ? std::format("{:.1f}", *sample) : std::string{"—"};
        };
        graphLabels[0]->setText(getStr("video/debug_buffer_graph", latest(*bufferGraph), bufferGraph->scale()));
        graphLabels[1]->setText(getStr("video/debug_sync_graph", latest(*syncGraph), syncGraph->scale()));
        if (!handle || !streams.current)
            return;
        const auto number = [this](const char* name) {
            std::int64_t value = 0;
            return mpv_get_property(handle, name, MPV_FORMAT_INT64, &value) >= 0
                ? std::to_string(value) : std::string{"—"};
        };
        const auto property = [this](const char* name) {
            char* value = mpv_get_property_string(handle, name);
            std::string result = value ? value : "—";
            mpv_free(value);
            return result;
        };
        const auto [tracks, selected] = audioTrackCounts();
        const auto resolution = streamResolution();
        const auto delivery = streams.current->seekable ? "video/direct_play"_i18n : "video/server_stream"_i18n;
        debugLines[0]->setText("video/debug_title"_i18n);
        debugLines[1]->setText(getStr("video/debug_stream", delivery,
            resolution.empty() ? "—" : resolution, property("video-format")));
        debugLines[2]->setText(getStr("video/debug_tracks", delivery, selected, tracks, property("audio-codec-name")));
        debugLines[3]->setText(getStr("video/debug_audio", number("audio-params/samplerate"),
            property("current-ao"), number("audio-out-params/samplerate")));
        debugLines[4]->setText(getStr("video/debug_timing", playbackTime(position()), number("frame-drop-count")));
        Application::requestRedraw();
    }

    void logAudioState(const char* event)
    {
        diagnostics::log("video", event);
        const auto [tracks, selected] = audioTrackCounts();
        diagnostics::log("video", "audio_tracks", tracks);
        diagnostics::log("video", "audio_tracks_selected", selected);
        int muted = 0;
        if (mpv_get_property(handle, "mute", MPV_FORMAT_FLAG, &muted) >= 0)
            diagnostics::log("video", "audio_muted", muted);
        std::int64_t rate = 0;
        if (mpv_get_property(handle, "audio-params/samplerate", MPV_FORMAT_INT64, &rate) >= 0)
            diagnostics::log("video", "audio_decoded_rate", static_cast<long>(rate));
        if (mpv_get_property(handle, "audio-out-params/samplerate", MPV_FORMAT_INT64, &rate) >= 0)
            diagnostics::log("video", "audio_device_rate", static_cast<long>(rate));
    }

    void logPerformance(bool flush = false)
    {
        if (!handle || performance.since == Clock::time_point{})
            return;
        const auto now = Clock::now();
        const auto elapsed = now - performance.since;
        if (!flush && elapsed < std::chrono::seconds(10))
            return;

        diagnostics::log("video_perf", "window_ms",
                         std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        diagnostics::log("video_perf", "frames", performance.frames);
        if (performance.frames) {
#ifdef JELLYFIN_NX_DEKO_VIDEO
            diagnostics::log("video_perf", "deko_render_avg_us", performance.renderUs / performance.frames);
            if (deko) {
                const auto stats=deko->stats();
                const auto count=stats.frames-lastDekoStats.frames;
                if (count) {
                    diagnostics::log("video_perf","deko_reuse_wait_avg_us",(stats.waitUs-lastDekoStats.waitUs)/count);
                    diagnostics::log("video_perf","deko_import_avg_us",(stats.importUs-lastDekoStats.importUs)/count);
                    diagnostics::log("video_perf","deko_submit_avg_us",(stats.submitUs-lastDekoStats.submitUs)/count);
                }
                diagnostics::log("video_perf","deko_mapping_creates",stats.mappingCreates-lastDekoStats.mappingCreates);
                diagnostics::log("video_perf","deko_mapping_hits",stats.mappingHits-lastDekoStats.mappingHits);
                lastDekoStats=stats;
            }
#else
            diagnostics::log("video_perf", "software_render_avg_us", performance.renderUs / performance.frames);
            diagnostics::log("video_perf", "upload_avg_us", performance.uploadUs / performance.frames);
            diagnostics::log("video_perf", "upload_peak_us", performance.uploadPeakUs);
#endif
        }
        const auto count = [this](const char* property, const char* event) {
            std::int64_t value = 0;
            if (mpv_get_property(handle, property, MPV_FORMAT_INT64, &value) >= 0)
                diagnostics::log("video_perf", event, static_cast<long>(value));
        };
        const auto scaled = [this](const char* property, const char* event, double unit) {
            double value = 0;
            if (mpv_get_property(handle, property, MPV_FORMAT_DOUBLE, &value) >= 0 &&
                std::isfinite(value) && std::abs(value * unit) <= 1'000'000'000)
                diagnostics::log("video_perf", event, std::lround(value * unit));
        };
        count("decoder-frame-drop-count", "decoder_drops_total");
        count("frame-drop-count", "renderer_drops_total");
        scaled("video-bitrate", "video_kbps", 0.001);
        scaled("estimated-vf-fps", "stream_fps_milli", 1000);
        scaled("demuxer-cache-duration", "cache_ms", 1000);
        scaled("avsync", "av_sync_ms", 1000);
        diagnostics::log("video_perf", "buffering", buffering);
        diagnostics::log("video_perf", "paused", paused);
#ifdef __SWITCH__
        for (const auto [index, subId, name] : {
                 std::tuple{0, static_cast<u64>(TickCountInfo_Total), "main_cpu_percent"},
                 std::tuple{1, static_cast<u64>(TickCountInfo_Core2), "main_core2_cpu_percent"}}) {
            const auto ticks = mainThreadTicks(subId);
            const auto previous = performance.mainTicks[index];
            if (ticks && previous && *ticks >= *previous && elapsed > std::chrono::milliseconds(0)) {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
                const double percent = 100.0 * armTicksToNs(*ticks - *previous) / ns;
                diagnostics::log("video_perf", name, std::lround(percent));
            }
        }
#endif
        performance = {};
        if (!flush)
            startPerformanceWindow(now);
    }

    void startPerformanceWindow(Clock::time_point now)
    {
        performance.since = now;
#ifdef __SWITCH__
        performance.mainTicks = {mainThreadTicks(TickCountInfo_Total), mainThreadTicks(TickCountInfo_Core2)};
#endif
    }

#ifdef __SWITCH__
    static std::optional<u64> mainThreadTicks(u64 subId)
    {
        const auto info = hosversionAtLeast(13, 0, 0) ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated;
        u64 ticks = 0;
        if (R_SUCCEEDED(svcGetInfo(&ticks, info, CUR_THREAD_HANDLE, subId)))
            return ticks;
        return std::nullopt;
    }
#endif

    void logVideoFormat()
    {
#ifdef JELLYFIN_NX_DEKO_VIDEO
        diagnostics::log("video_perf", "renderer_deko3d");
#endif
        diagnostics::log("video_perf", streams.current->seekable ? "direct_play" : "server_stream");
        diagnostics::log("video_perf", "render_width", renderWidth);
        diagnostics::log("video_perf", "render_height", renderHeight);
        std::int64_t value = 0;
        if (mpv_get_property(handle, "video-params/w", MPV_FORMAT_INT64, &value) >= 0)
            diagnostics::log("video_perf", "source_width", static_cast<long>(value));
        if (mpv_get_property(handle, "video-params/h", MPV_FORMAT_INT64, &value) >= 0)
            diagnostics::log("video_perf", "source_height", static_cast<long>(value));
        if (char* codec = mpv_get_property_string(handle, "video-format")) {
            const std::string_view name(codec);
            using CodecEvent = std::pair<std::string_view, const char*>;
            constexpr CodecEvent codecs[]{{"h264", "codec_h264"}, {"hevc", "codec_hevc"},
                {"vp9", "codec_vp9"}, {"av1", "codec_av1"}};
            const auto match = std::ranges::find(codecs, name, &CodecEvent::first);
            diagnostics::log("video_perf", match == std::end(codecs) ? "codec_other" : match->second);
            mpv_free(codec);
        }
        if (char* decoder = mpv_get_property_string(handle, "hwdec-current")) {
            const std::string_view name(decoder);
            if (name == "nvtegra" || name == "nvtegra-copy")
                diagnostics::log("video_perf", name == "nvtegra-copy" ? "hwdec_nvtegra_copy" : "hwdec_nvtegra");
            else
                diagnostics::log("video_perf", name == "no" ? "hwdec_software" : "hwdec_other");
            mpv_free(decoder);
        } else {
            diagnostics::log("video_perf", "hwdec_unknown");
        }
    }

    void tick()
    {
        if (!loaded)
            return;
        for (;;) {
            const auto* event = mpv_wait_event(handle, 0);
            if (event->event_id == MPV_EVENT_NONE)
                break;
            if (event->event_id == MPV_EVENT_START_FILE) {
                activeEntry = static_cast<const mpv_event_start_file*>(event->data)->playlist_entry_id;
                awaitingStart = false;
            } else if (event->event_id == MPV_EVENT_COMMAND_REPLY &&
                       event->reply_userdata == loadCommand && event->error < 0) {
                diagnostics::log("video", "mpv_load_failed", event->error);
                awaitingStart = false;
                state = State::Failed;
                showState();
            } else if (awaitingStart) {
                // A replacement can leave events for the old file in the queue.
                continue;
            } else if (event->event_id == MPV_EVENT_FILE_LOADED) {
                diagnostics::log("video", streams.current->seekable ? "audio_direct_play" : "audio_server_stream");
                logAudioState("audio_file_loaded");
            } else if (event->event_id == MPV_EVENT_AUDIO_RECONFIG) {
                logAudioState("audio_reconfigured");
            } else if (event->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                logAudioState("audio_playback_restart");
                diagnostics::log("video", "playback_started");
                if (char* name = mpv_get_property_string(handle, "current-ao")) {
                    const std::string_view driver(name);
                    if (driver == "sdl" || driver == "hos")
                        diagnostics::log("video", driver == "sdl" ? "audio_output_sdl" : "audio_output_hos");
                    mpv_free(name);
                } else {
                    diagnostics::log("video", "audio_output_missing");
                }
                std::int64_t rate = 0;
                if (mpv_get_property(handle, "audio-out-params/samplerate", MPV_FORMAT_INT64, &rate) >= 0)
                    diagnostics::log("video", "audio_output_rate", static_cast<long>(rate));
                if (mpv_get_property(handle, "audio-params/samplerate", MPV_FORMAT_INT64, &rate) >= 0)
                    diagnostics::log("video", "audio_source_rate", static_cast<long>(rate));
                else
                    diagnostics::log("video", "audio_source_missing");
                int actualPause = paused;
                if (mpv_get_property(handle, "pause", MPV_FORMAT_FLAG, &actualPause) >= 0)
                    paused = actualPause != 0;
                state = paused ? State::Paused : State::Playing;
                updatePlaybackMode();
                showState();
                if (performance.since == Clock::time_point{}) {
                    logVideoFormat();
                    startPerformanceWindow(Clock::now());
                }
            } else if (event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
                updatePlaybackMode();
            } else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
                consume(*static_cast<const mpv_event_property*>(event->data));
            } else if (event->event_id == MPV_EVENT_END_FILE) {
                const auto& result = *static_cast<const mpv_event_end_file*>(event->data);
                if (result.playlist_entry_id != activeEntry)
                    continue;
                logPerformance(true);
                state = result.reason == MPV_END_FILE_REASON_EOF && !streams.current->failed ? State::Ended : State::Failed;
                if (state == State::Ended)
                    diagnostics::log("video", "ended");
                else
                    diagnostics::log("video", "mpv_playback_failed", result.error);
                showState();
            }
        }
        if (scrubPosition && Application::getCurrentFocus() != progressTrack) {
            scrubPosition.reset();
            showStatus();
        }
        if (const auto now = Clock::now(); now - cacheSampled >= std::chrono::milliseconds(250)) {
            cacheSampled = now;
            refreshCache();
            if (!overlay->isHidden())
                updateTimeline();
        }
        if (nextPrompt) {
            const bool prompt = duration > 0 && canAutoHide() && duration - position() <= 15;
            const auto visibility = prompt ? Visibility::VISIBLE : Visibility::GONE;
            if (nextPrompt->getVisibility() != visibility) {
                nextPrompt->setVisibility(visibility);
                Application::requestRedraw();
            }
        }
        if (canAutoHide() && !overlay->isHidden()) {
            const auto now = Clock::now();
            if (!hasPlayerFocus())
                lastInput = now;
            else if (!scrubPosition && now - lastInput >= std::chrono::seconds(3))
                hideControls();
        }
        if (sampleDebugGraphs(Clock::now()) && debugPanel->getVisibility() == Visibility::VISIBLE)
            updateDebugPanel();
        logPerformance();
        if (!renderer)
            return;
        bool resized = false;
#ifdef JELLYFIN_NX_DEKO_VIDEO
        if (state == State::Failed && !deko)
            return;
        try {
            resized = resizeRenderTarget();
        } catch (const std::exception& error) {
            diagnostics::log("video", "deko_resize_failed");
            std::fprintf(stderr, "deko3d resize: %s\n", error.what());
            state = State::Failed;
            showState();
            return;
        }
#endif
        const bool pending = renderPending.exchange(false);
        if (!pending && !resized)
            return;
        // A paused frame remains valid even when mpv has no new frame event.
        // Re-render it once into a replacement output surface after docking.
        if (!(mpv_render_context_update(renderer) & MPV_RENDER_UPDATE_FRAME) && !resized)
            return;
        drawFrame();
    }

#ifdef JELLYFIN_NX_AUDIO_SWITCH_PROBE
    void* diagnosticHandle() const { return handle; }
#endif
private:
#ifdef JELLYFIN_NX_DEKO_VIDEO
    VideoDekoStats lastDekoStats{};
    int renderWidth = 1280;
    int renderHeight = 720;
#else
    static constexpr int renderWidth = 640;
    static constexpr int renderHeight = 360;
#endif

    struct {
        Clock::time_point since{};
        long frames = 0;
        long renderUs = 0;
        long uploadUs = 0;
        long uploadPeakUs = 0;
#ifdef __SWITCH__
        std::array<std::optional<u64>, 2> mainTicks;
#endif
    } performance;
    Clock::time_point openedAt{};

    enum class State { Opening, Playing, Paused, Ended, Failed };
    State state = State::Opening;
    VideoPlayer& view;
    StreamSlot streams;
    std::uint64_t nextLoadId = 0;
    std::uint64_t loadCommand = 0;
    std::int64_t activeEntry = 0;
    bool awaitingStart = false;
    std::function<void(VideoSetting)> selectSetting;
    std::function<void(double)> scrub;
    double startSeconds = 0;
    double duration;
    mpv_handle* handle = nullptr;
    mpv_render_context* renderer = nullptr;
#ifdef JELLYFIN_NX_DEKO_VIDEO
    std::unique_ptr<VideoDeko> deko;
#endif
    std::unique_ptr<unsigned char, decltype(&std::free)> pixels{nullptr, std::free};
    std::atomic_bool renderPending = false;
    Image* picture = nullptr;
    Box* overlay = nullptr;
    Box* debugPanel = nullptr;
    std::array<Label*, 6> debugLines{};
    std::array<Label*, 2> graphLabels{};
    PlaybackGraph* bufferGraph = nullptr;
    PlaybackGraph* syncGraph = nullptr;
    Image* seekPreview = nullptr;
    double userSubtitleDelay = 0;
    std::int64_t externalSubtitleId = -1;
    Clock::time_point debugSampled{};
    PlaybackTimeline* progressTrack = nullptr;
    std::vector<video_cache::Range> cacheRanges;
    Clock::time_point cacheSampled{};
    Button* button = nullptr;
    Button* seekBack = nullptr;
    Button* seekForward = nullptr;
    Button* nextEpisode = nullptr;
    std::array<Button*, 6> streamControls{};
    Label* status = nullptr;
    Label* playbackMode = nullptr;
    Box* nextPrompt = nullptr;

    void updatePlaybackMode()
    {
        const auto resolution = streamResolution();
        const auto mode = streams.current->seekable ? "video/direct_play"_i18n : "video/server_stream"_i18n;
        playbackMode->setText(resolution.empty() ? mode : mode + " · " + resolution);
    }

    int trackValue(bool subtitles, int streamIndex) const
    {
        mpv_node tracks{};
        if (mpv_get_property(handle, "track-list", MPV_FORMAT_NODE, &tracks) < 0)
            return -1;
        const auto member = [](const mpv_node& map, const std::string_view key) -> const mpv_node* {
            if (map.format == MPV_FORMAT_NODE_MAP) {
                for (int i = 0; i < map.u.list->num; ++i)
                    if (key == map.u.list->keys[i])
                        return &map.u.list->values[i];
            }
            return nullptr;
        };
        int result = -1;
        if (tracks.format == MPV_FORMAT_NODE_ARRAY) {
            for (int i = 0; i < tracks.u.list->num; ++i) {
                const auto& track = tracks.u.list->values[i];
                const auto* type = member(track, "type");
                const auto* id = member(track, "id");
                const auto* index = member(track, "ff-index");
                const auto* selected = member(track, "selected");
                if (!type || type->format != MPV_FORMAT_STRING ||
                    std::string_view(type->u.string) != (subtitles ? "sub" : "audio") ||
                    !id || id->format != MPV_FORMAT_INT64 || !index || index->format != MPV_FORMAT_INT64 ||
                    (subtitles && id->u.int64 == externalSubtitleId))
                    continue;
                if ((streamIndex >= 0 && index->u.int64 == streamIndex) ||
                    (streamIndex < 0 && selected && selected->format == MPV_FORMAT_FLAG && selected->u.flag)) {
                    result = streamIndex >= 0 ? id->u.int64 : index->u.int64;
                    break;
                }
            }
        }
        mpv_free_node_contents(&tracks);
        return result;
    }

    Clock::time_point lastInput = Clock::now();
    double elapsed = 0;
    bool loaded = false;
    bool paused = false;
    bool buffering = false;
    bool screenDimmingInhibited = false;
    std::optional<double> scrubPosition;
    std::string setupError;

    Button* control(Box* parent, const char* id, const char* glyph, const std::string& label, VideoSetting setting)
    {
        auto* control = new Button();
        control->setId(id);
        control->setStyle(&BUTTONSTYLE_BORDERLESS);
        control->setTextColor(nvgRGB(255, 255, 255));
        control->setBackgroundColor(nvgRGBA(255, 255, 255, 28));
        control->setDimensions(52, 52);
        control->setShrink(0);
        control->setPadding(0);
        control->registerClickAction([this, setting](View*) {
            showControls();
            selectSetting(setting);
            return true;
        });
        setControlIcon(control, glyph, label);
        parent->addView(control);
        return control;
    }

    bool canAutoHide() const { return state == State::Playing && !buffering; }
    bool canSeek() const { return state == State::Playing || state == State::Paused; }

    bool seek(VideoSetting setting)
    {
        if (!canSeek())
            return false;
        showControls();
        selectSetting(setting);
        return true;
    }

    bool hasPlayerFocus() const
    {
        for (auto* focus = Application::getCurrentFocus(); focus; focus = focus->getParent())
            if (focus == &view)
                return true;
        return false;
    }

    void showControls()
    {
        lastInput = Clock::now();
        if (!overlay->isHidden())
            return;
        overlay->setVisibility(Visibility::VISIBLE);
        overlay->show({}, !Application::getReduceMotion(), 160);
        view.setFocusable(false);
        if (Application::getCurrentFocus() == &view)
            Application::giveFocus(overlay);
        Application::requestRedraw();
    }

    void hideControls()
    {
        view.setFocusable(true);
        if (hasPlayerFocus())
            Application::giveFocus(&view);
        overlay->hide([panel = overlay] {
            if (panel->isHidden())
                panel->setVisibility(Visibility::INVISIBLE);
        }, !Application::getReduceMotion(), 160);
        Application::requestRedraw();
    }

    void setOption(const char* key, const char* value, bool optional = false)
    {
        const int result = mpv_set_option_string(handle, key, value);
        if (result < 0 && !(optional && result == MPV_ERROR_OPTION_NOT_FOUND)) {
            diagnostics::log("video", "mpv_option_failed", result);
            throw std::runtime_error(std::string(key) + ": " + mpv_error_string(result));
        }
    }

#ifdef JELLYFIN_NX_DEKO_VIDEO
    bool resizeRenderTarget()
    {
        // Aurore updates the physical framebuffer size before the app tick;
        // its logical content size stays independent of display resolution.
        const auto physicalWidth = Application::framebufferWidth;
        const auto physicalHeight = Application::framebufferHeight;
        const int width = physicalWidth && physicalHeight ? static_cast<int>(std::min(physicalWidth, 1920u)) : 1280;
        const int height = physicalWidth && physicalHeight ? static_cast<int>(std::min(physicalHeight, 1080u)) : 720;
        if (deko && renderWidth == width && renderHeight == height)
            return false;

        // Destruction drains both queues, deletes the old NanoVG wrappers and
        // clears picture. Do it before creating/registering replacement slots.
        deko.reset();
        deko = std::make_unique<VideoDeko>(*picture, width, height);
        renderWidth = width;
        renderHeight = height;
        lastDekoStats = {};
        diagnostics::log("video_perf", "render_width", renderWidth);
        diagnostics::log("video_perf", "render_height", renderHeight);
        Application::requestRedraw();
        return true;
    }
#endif

    void initialize(const std::string& audio, const std::string& subtitles)
    {
        handle = mpv_create();
#ifdef JELLYFIN_NX_DEKO_VIDEO
        resizeRenderTarget();
        if (!handle)
            throw std::runtime_error("Could not allocate playback");
#else
        pixels.reset(static_cast<unsigned char*>(std::aligned_alloc(64, renderWidth * renderHeight * 4)));
        if (!handle || !pixels)
            throw std::runtime_error("Could not allocate playback");
#endif

        setOption("config", "no");
        setOption("terminal", "no");
        // Builds without scripting omit these options entirely.
        setOption("load-scripts", "no", true);
        setOption("ytdl", "no", true);
        setOption("autoload-files", "no");
        setOption("sub-auto", "no");
        setOption("audio-file-auto", "no");
        setOption("vo", "libmpv");
        // Keep software conversions efficient for the desktop renderer and
        // any format-conversion filters ahead of the Switch GPU backend.
        setOption("sws-scaler", "bilinear");
        setOption("sws-fast", "yes");
#ifdef __SWITCH__
        // Share NVTEGRA planes with deko3d; mpv can fall back to CPU decoding when
        // NVTEGRA is unavailable for the source. RGB conversion stays on GPU.
        setOption("hwdec", "nvtegra");
        setOption("hwdec-codecs", "h264,hevc");
        // Use SDL's audio buffering before falling back to mpv's native HOS driver.
        setOption("ao", "sdl,hos");
#else
        setOption("ao", "sdl");
#endif
        setOption("demuxer", "lavf");
        setOption("demuxer-lavf-o", "enable_drefs=0,use_absolute_path=0,format_whitelist=%21%mov,matroska,webm,srt");
        // The custom jellyfinnx:// callback does not advertise itself as a
        // network stream to mpv, so enable its packet cache explicitly.
        setOption("cache", "yes");
        setOption("cache-on-disk", "no");
        setOption("cache-secs", "120");
        setOption("demuxer-seekable-cache", "yes");
        setOption("demuxer-max-bytes", video_cache::ForwardBytes);
        setOption("demuxer-max-back-bytes", video_cache::BackwardBytes);
        setOption("demuxer-donate-buffer", "no");
        setOption("audio-channels", "stereo");
        setOption("audio-samplerate", "48000");
        setOption("audio-format", "s16");
        setOption("gapless-audio", "yes");
#ifdef JELLYFIN_NX_AUDIO_SWITCH_PROBE
        if (const char* gapless = std::getenv("JF_AUDIO_GAPLESS"))
            setOption("gapless-audio", gapless);
        if (const char* path = std::getenv("JF_AUDIO_LOG_FILE")) {
            setOption("log-file", path);
            setOption("msg-level", "all=warn,cplayer=debug,ao=debug,ad=debug,af=debug,demux=debug");
        }
#endif
        if (!audio.empty())
            setOption("alang", audio.c_str());
        if (subtitles == "off")
            setOption("sid", "no");
        else if (!subtitles.empty())
            setOption("slang", subtitles.c_str());
        if (const int result = mpv_initialize(handle); result < 0) {
            diagnostics::log("video", "mpv_init_failed", result);
            throw std::runtime_error("Could not initialize playback");
        }
        if (const int result = mpv_stream_cb_add_ro(handle, "jellyfinnx", &streams, HttpStream::open); result < 0) {
            diagnostics::log("video", "mpv_stream_registration_failed", result);
            throw std::runtime_error("Could not initialize playback");
        }

        mpv_render_param parameters[]{
#ifdef JELLYFIN_NX_DEKO_VIDEO
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>("deko3d")},
#else
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_SW)},
#endif
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        if (const int result = mpv_render_context_create(&renderer, handle, parameters); result < 0) {
            diagnostics::log("video", "mpv_render_init_failed", result);
            throw std::runtime_error("Could not initialize the video surface");
        }
        mpv_render_context_set_update_callback(renderer, [](void* data) {
            static_cast<Playback*>(data)->renderPending = true;
        }, this);
        mpv_observe_property(handle, 1, "pause", MPV_FORMAT_FLAG);
        mpv_observe_property(handle, 2, "time-pos", MPV_FORMAT_DOUBLE);
        mpv_observe_property(handle, 3, "paused-for-cache", MPV_FORMAT_FLAG);
        if (duration <= 0)
            mpv_observe_property(handle, 4, "duration", MPV_FORMAT_DOUBLE);
        loaded = true;
    }

    bool load(const std::string& url, const std::string& authorization, double position, bool pause, bool seekable)
    {
        const auto id = ++nextLoadId;
        auto source = std::make_shared<StreamSource>(url, authorization, id, seekable);
        const bool local = authorization.empty() && url.starts_with("sdmc:/switch/jellyfin_nx/downloads/")
            && url.substr(35) != "." && url.substr(35) != ".." && url.find_last_of('/') == 34;
        const std::string formats = local ? "mov,matroska,webm,srt,mp3,flac,ogg,wav,aiff,avi,mpegts,mpeg,aac,ac3,eac3,asf,rm,ape,wv,flv" : "mov,matroska,webm,srt";
        const auto lavf = "enable_drefs=0,use_absolute_path=0,format_whitelist=%" + std::to_string(formats.size()) + "%" + formats;
        if (mpv_set_property_string(handle,"demuxer-lavf-o",lavf.c_str()) < 0) return false;

        int targetPause = pause;
        if (const int result = mpv_set_property(handle, "pause", MPV_FORMAT_FLAG, &targetPause); result < 0) {
            diagnostics::log("video", "mpv_pause_failed", result);
            return false;
        }

        // Select the known Jellyfin container explicitly, including after an
        // external SRT temporarily changes the forced demuxer.
        if (const int result = mpv_set_property_string(handle, "demuxer-lavf-format", source->demuxer());
            result < 0) {
            diagnostics::log("video", "demuxer_selection_failed", result);
            return false;
        }
        diagnostics::log("video", seekable ? "demuxer_direct_container" : "demuxer_progressive_mp4");

        const auto start = seekable && position > 0 ? std::to_string(position) : std::string{"none"};
        if (const int result = mpv_set_property_string(handle, "start", start.c_str()); result < 0) {
            diagnostics::log("video", "mpv_start_failed", result);
            return false;
        }

        const bool hadPerformanceWindow = performance.since != Clock::time_point{};
        logPerformance(true);
        std::shared_ptr<StreamSource> previous;
        {
            std::lock_guard lock(streams.mutex);
            previous = std::exchange(streams.current, source);
        }
        const char* command[]{"loadfile", local ? source->url.c_str() : source->uri.c_str(), "replace", nullptr};
        if (const int result = mpv_command_async(handle, id, command); result < 0) {
            {
                std::lock_guard lock(streams.mutex);
                streams.current = std::move(previous);
            }
            int previousPause = paused;
            mpv_set_property(handle, "pause", MPV_FORMAT_FLAG, &previousPause);
            diagnostics::log("video", "mpv_load_failed", result);
            if (hadPerformanceWindow)
                startPerformanceWindow(Clock::now());
            return false;
        }

        if (externalSubtitleId >= 0) {
            externalSubtitleId = -1;
            double delay = userSubtitleDelay;
            mpv_set_property(handle, "sub-delay", MPV_FORMAT_DOUBLE, &delay);
        }
        openedAt = Clock::now();
        bufferGraph->clear();
        syncGraph->clear();
        debugSampled = {};
        diagnostics::log("video", "loading");
        loadCommand = id;
        awaitingStart = true;
        cacheRanges.clear();
        cacheSampled = {};
        state = State::Opening;
        startSeconds = seekable ? 0 : position;
        elapsed = seekable ? position : 0;
        paused = pause;
        buffering = false;
        scrubPosition.reset();
        updatePlaybackMode();
        showState();
        return true;
    }

    void toggle()
    {
        if (state == State::Ended && selectSetting) {
            selectSetting(VideoSetting::Replay);
        } else if (state == State::Failed && loaded && selectSetting) {
            selectSetting(VideoSetting::Retry);
        } else if ((state == State::Ended || state == State::Failed) && loaded && streams.current) {
            const auto source = streams.current;
            load(source->url, source->authorization, startSeconds, false, source->seekable);
        } else if (state == State::Playing || state == State::Paused) {
            int targetPause = !paused;
            if (const int result = mpv_set_property(handle, "pause", MPV_FORMAT_FLAG, &targetPause); result < 0) {
                diagnostics::log("video", "mpv_pause_failed", result);
                return;
            }
            paused = targetPause != 0;
            state = paused ? State::Paused : State::Playing;
            showState();
        }
    }

    void consume(const mpv_event_property& property)
    {
        if (!property.data)
            return;
        const std::string_view name = property.name;
        if (name == "pause") {
            paused = *static_cast<const int*>(property.data) != 0;
            if (state == State::Playing || state == State::Paused) {
                state = paused ? State::Paused : State::Playing;
                showState();
            }
        } else if (name == "paused-for-cache") {
            const bool next = *static_cast<const int*>(property.data) != 0;
            if (next != buffering)
                diagnostics::log("video", next ? "buffering_started" : "buffering_ended");
            buffering = next;
            showState();
        } else {
            const auto value = *static_cast<const double*>(property.data);
            if (!std::isfinite(value))
                return;
            if (name == "duration" && value > 0) {
                duration = startSeconds + value;
                showStatus();
            } else if (name == "time-pos") {
                const auto was = static_cast<int>(position());
                elapsed = std::clamp(value, 0.0, 359999.0);
                if (was != static_cast<int>(position()))
                    showStatus();
            }
        }
    }

    void showStatus()
    {
        progressTrack->setVisibility(duration > 0 ? Visibility::VISIBLE : Visibility::GONE);
        updateTimeline();
        switch (state) {
            case State::Opening: status->setText("video/opening"_i18n); break;
            case State::Ended: status->setText("video/finished"_i18n); break;
            case State::Failed:
                status->setText(setupError.empty() ? "video/error"_i18n : getStr("video/error_detail", setupError));
                break;
            case State::Playing:
            case State::Paused: {
                const auto time = playbackTime(scrubPosition.value_or(position()));
                status->setText(getStr("video/time",
                    buffering ? "video/buffering"_i18n
                              : state == State::Playing ? "video/playing"_i18n : "video/paused"_i18n,
                    duration > 0 ? getStr("video/timeline", time, playbackTime(duration)) : time));
                break;
            }
        }
    }

    void inhibitScreenDimming(bool inhibit)
    {
        if (std::exchange(screenDimmingInhibited, inhibit) != inhibit)
            Application::getPlatform()->disableScreenDimming(inhibit, "Video playback", "Jellyfin NX");
    }

    void showState()
    {
        inhibitScreenDimming(state == State::Playing);
        showControls();
        showStatus();
        const bool canRetry = loaded && (selectSetting || streams.current);
        const auto controlState = state == State::Opening || (state == State::Failed && !canRetry)
            ? ButtonState::DISABLED : ButtonState::ENABLED;
        button->setState(controlState);
        for (auto* control : streamControls) {
            if (control) {
                control->setState(controlState);
                control->setBackgroundColor(nvgRGBA(255, 255, 255, 28));
            }
        }
        if (state == State::Playing)
            setControlIcon(button, "\uE034", "video/pause"_i18n);
        else if (state == State::Failed)
            setControlIcon(button, "\uE042", "app/retry"_i18n);
        else if (state == State::Ended)
            setControlIcon(button, "\uE042", "video/replay"_i18n);
        else
            setControlIcon(button, "\uE037", "video/play"_i18n);
        if (seekBack) {
            const auto state = canSeek() ? ButtonState::ENABLED : ButtonState::DISABLED;
            seekBack->setState(state);
            seekForward->setState(state);
            const auto color = nvgRGBA(255, 255, 255, canSeek() ? 255 : 100);
            seekBack->setTextColor(color);
            seekForward->setTextColor(color);
            seekBack->setBackgroundColor(nvgRGBA(255, 255, 255, 28));
            seekForward->setBackgroundColor(nvgRGBA(255, 255, 255, 28));
        }
    }

    void drawFrame()
    {
        // mpv owns timing and subtitle generation; the Switch backend uploads
        // YUV planes and converts/scales/blends them in deko3d shaders.
        int dimensions[]{renderWidth, renderHeight};
#ifndef JELLYFIN_NX_DEKO_VIDEO
        size_t stride = renderWidth * 4;
#endif
        int waitForTarget = 0;
        mpv_render_param parameters[]{
            {MPV_RENDER_PARAM_SW_SIZE, dimensions},
#ifdef JELLYFIN_NX_DEKO_VIDEO
            {static_cast<mpv_render_param_type>(JF_MPV_DEKO_TARGET), &deko->target()},
#else
            {MPV_RENDER_PARAM_SW_FORMAT, const_cast<char*>("rgb0")},
            {MPV_RENDER_PARAM_SW_STRIDE, &stride},
            {MPV_RENDER_PARAM_SW_POINTER, pixels.get()},
#endif
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &waitForTarget},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const auto begin = Clock::now();
        if (const int result = mpv_render_context_render(renderer, parameters); result < 0) {
            diagnostics::log("video", "render_failed", result);
            state = State::Failed;
            showState();
            return;
        }
#ifndef JELLYFIN_NX_DEKO_VIDEO
        for (size_t alpha = 3; alpha < renderWidth * renderHeight * 4; alpha += 4)
            pixels.get()[alpha] = 255;
        const auto renderEnd = Clock::now();
        picture->setImageFromRGBA(pixels.get(), renderWidth, renderHeight);
#else
        const auto renderEnd = Clock::now();
#endif
        const auto uploadEnd = Clock::now();
        if (openedAt != Clock::time_point{} && performance.since != Clock::time_point{}) {
            diagnostics::log("video_perf", "first_frame_ms",
                             std::chrono::duration_cast<std::chrono::milliseconds>(uploadEnd - openedAt).count());
            openedAt = {};
        }
        if (performance.since != Clock::time_point{}) {
            const long upload = std::chrono::duration_cast<std::chrono::microseconds>(uploadEnd - renderEnd).count();
            ++performance.frames;
            performance.renderUs += std::chrono::duration_cast<std::chrono::microseconds>(renderEnd - begin).count();
            performance.uploadUs += upload;
            performance.uploadPeakUs = std::max(performance.uploadPeakUs, upload);
        }
        Application::requestRedraw();
    }
};

VideoPlayer::VideoPlayer(const std::string& url, const std::string& authorization, const std::string& title,
                         const std::string& audio, const std::string& subtitles,
                         double startSeconds, double durationSeconds, std::function<void(VideoSetting)> selectSetting,
                         bool startPaused, bool hasNextEpisode, bool seekable, std::function<void(double)> scrub)
    : Box(Axis::COLUMN), player(std::make_unique<Playback>(*this, url, authorization, title, audio, subtitles,
                                                          startSeconds, durationSeconds, std::move(selectSetting), startPaused,
                                                          hasNextEpisode, seekable, std::move(scrub)))
{
}

VideoPlayer::~VideoPlayer() = default;

void VideoPlayer::tick()
{
    player->tick();
}

void VideoPlayer::stop()
{
    player->stop();
}

bool VideoPlayer::reload(const std::string& url, const std::string& authorization, double startSeconds, bool paused, bool seekable)
{
    return player->reload(url, authorization, startSeconds, paused, seekable);
}

double VideoPlayer::position() const { return player->position(); }
bool VideoPlayer::isPaused() const { return player->isPaused(); }

bool VideoPlayer::seekTo(double seconds) { return player->seekTo(seconds); }
bool VideoPlayer::selectTrack(bool subtitles, int streamIndex) { return player->selectTrack(subtitles, streamIndex); }
int VideoPlayer::activeTrack(bool subtitles) const { return player->activeTrack(subtitles); }
void VideoPlayer::setSubtitleStyle(int size, int backgroundPercent) { player->setSubtitleStyle(size, backgroundPercent); }
std::string VideoPlayer::streamResolution() const { return player->streamResolution(); }
bool VideoPlayer::isPlaying() const { return player->isPlaying(); }
bool VideoPlayer::isEnded() const { return player->isEnded(); }
bool VideoPlayer::isFailed() const { return player->isFailed(); }

bool VideoPlayer::setExternalSubtitle(const std::string& srt) { return player->setExternalSubtitle(srt); }
bool VideoPlayer::clearExternalSubtitle() { return player->clearExternalSubtitle(); }

void VideoPlayer::setPaused(bool value) { player->setPaused(value); }
void VideoPlayer::setSubtitleDelay(double seconds) { player->setSubtitleDelay(seconds); }

std::optional<double> VideoPlayer::previewPosition() const { return player->previewPosition(); }
aurore::Image* VideoPlayer::previewImage() { return player->previewImage(); }
#ifdef JELLYFIN_NX_AUDIO_SWITCH_PROBE
void* VideoPlayer::diagnosticHandle() const { return player->diagnosticHandle(); }
#endif

std::vector<std::pair<int,std::string>> VideoPlayer::tracks(bool subtitles) const { return player->tracks(subtitles); }
