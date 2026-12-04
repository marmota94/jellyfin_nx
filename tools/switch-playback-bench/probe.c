// SPDX-License-Identifier: GPL-3.0-or-later
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <libavutil/hwcontext.h>

static FILE *diagnostic;

typedef struct {
    const char *label;
    const char *clip;
    int width, height;
    const char *hwdec;
    const char *audio;
    bool subtitles;
    bool reference;
} Case;

static const Case cases[] = {
    {"AVC original scaler control", "h264-1080p-4m", 1280, 720, "no", "sdl", false, true},
    {"AVC 720p 4M", "h264-720p-4m", 1280, 720, "no", "sdl", false, false},
    {"AVC 1080p 4M", "h264-1080p-4m", 1280, 720, "no", "sdl", false, false},
    {"AVC 1080p 8M", "h264-1080p-8m", 1280, 720, "no", "sdl", false, false},
    {"HEVC 1080p 4M", "hevc-1080p-4m", 1280, 720, "no", "sdl", false, false},
    {"HEVC Main10 1080p 4M", "hevc10-1080p-4m", 1280, 720, "no", "sdl", false, false},
    {"AVC render 360p", "h264-1080p-4m", 640, 360, "no", "sdl", false, false},
    {"AVC render 1080p", "h264-1080p-4m", 1920, 1080, "no", "sdl", false, false},
    {"AVC NVTEGRA", "h264-1080p-4m", 1280, 720, "nvtegra-copy", "sdl", false, false},
    {"HEVC NVTEGRA", "hevc-1080p-4m", 1280, 720, "nvtegra-copy", "sdl", false, false},
    {"HEVC Main10 NVTEGRA", "hevc10-1080p-4m", 1280, 720, "nvtegra-copy", "sdl", false, false},
    {"AVC baseline + local SRT", "h264-1080p-4m", 1280, 720, "no", "sdl", true, false},
    {"AVC NVTEGRA + local SRT", "h264-1080p-4m", 1280, 720, "nvtegra-copy", "sdl", true, false},
    {"AVC video only", "h264-1080p-4m", 1280, 720, "no", "off", false, false},
    {"AVC audio only SDL", "h264-1080p-4m", 0, 0, "no", "sdl", false, false},
    {"AVC audio only HOS", "h264-1080p-4m", 0, 0, "no", "hos", false, false},
};

static uint64_t nanotime(void)
{
    return armTicksToNs(armGetSystemTick());
}

static bool cpu_ticks(uint64_t *ticks, TickCountInfo core)
{
    return R_SUCCEEDED(svcGetInfo(ticks, hosversionAtLeast(13, 0, 0)
        ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated, CUR_THREAD_HANDLE, core));
}

static double thread_usage(uint64_t start, uint64_t end, uint64_t elapsed)
{
    return elapsed && end >= start ? armTicksToNs(end - start) * 100.0 / elapsed : -1;
}

static void play(const Case *test, FILE *csv)
{
    const bool video = test->width != 0;
    const bool audio = strcmp(test->audio, "off") != 0;
    mpv_handle *mpv = mpv_create();
    mpv_render_context *context = NULL;
    size_t stride = (size_t)test->width * 4;
    unsigned char *pixels = video ? aligned_alloc(64, stride * (size_t)test->height) : NULL;
    int result = MPV_ERROR_NOMEM;
    int end_reason = -1, frames = 0, subtitle_selected = 0;
    int64_t dropped = -1, decoder_drops = -1, audio_rate = -1;
    uint64_t began = 0, first = 0, elapsed = 0, render_total = 0, render_max = 0, next_sample = 0;
    uint64_t cpu_start = 0, cpu_end = 0, core2_start = 0, core2_end = 0;
    bool sampled = false, sampled_core2 = false;
    char *hwdec = NULL, *ao = NULL;
    if (!mpv || (video && !pixels))
        goto done;
    if (diagnostic) {
        fprintf(diagnostic, "\nCASE %s\n", test->label);
        fflush(diagnostic);
        mpv_request_log_messages(mpv, "v");
    }

    const char *options[][2] = {
        {"config", "no"}, {"terminal", "no"}, {"vo", "libmpv"},
        {"vid", video ? "auto" : "no"}, {"aid", audio ? "auto" : "no"},
        {"ao", audio ? test->audio : "null"}, {"sid", "no"},
        {"autoload-files", "no"}, {"audio-format", "s16"},
        {"audio-samplerate", "48000"}, {"audio-channels", "stereo"},
        {"gapless-audio", "yes"}, {"hwdec", test->hwdec}, {"hwdec-codecs", "h264,hevc"}
    };
    for (size_t index = 0; index < sizeof(options) / sizeof(options[0]); ++index) {
        result = mpv_set_option_string(mpv, options[index][0], options[index][1]);
        if (result < 0)
            goto done;
    }
    if (!test->reference) {
        if ((result = mpv_set_option_string(mpv, "sws-scaler", "bilinear")) < 0 ||
            (result = mpv_set_option_string(mpv, "sws-fast", "yes")) < 0)
            goto done;
    }
    if ((result = mpv_initialize(mpv)) < 0)
        goto done;

    mpv_render_param api[] = {{MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_SW}, {0, NULL}};
    if (video && (result = mpv_render_context_create(&context, mpv, api)) < 0)
        goto done;

    int dimensions[] = {test->width, test->height};
    int wait = 0;
    mpv_render_param target[] = {{MPV_RENDER_PARAM_SW_SIZE, dimensions},
        {MPV_RENDER_PARAM_SW_FORMAT, "rgb0"}, {MPV_RENDER_PARAM_SW_STRIDE, &stride},
        {MPV_RENDER_PARAM_SW_POINTER, pixels}, {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &wait}, {0, NULL}};

    char file[96];
    snprintf(file, sizeof(file), "romfs:/%s.mp4", test->clip);
    const char *command[] = {"loadfile", file, "replace", NULL};
    began = nanotime();
    sampled = cpu_ticks(&cpu_start, TickCountInfo_Total);
    sampled_core2 = cpu_ticks(&core2_start, TickCountInfo_Core2);
    if ((result = mpv_command(mpv, command)) < 0)
        goto done;

    while (appletMainLoop() && nanotime() - began < UINT64_C(30000000000)) {
        const mpv_event *event;
        while ((event = mpv_wait_event(mpv, 0))->event_id != MPV_EVENT_NONE) {
            if (diagnostic && event->event_id == MPV_EVENT_LOG_MESSAGE) {
                const mpv_event_log_message *message = event->data;
                fprintf(diagnostic, "[%s] %s: %s", message->level, message->prefix, message->text);
                fflush(diagnostic);
            }
            if (event->event_id == MPV_EVENT_END_FILE) {
                const mpv_event_end_file *end = event->data;
                result = end->error;
                end_reason = end->reason;
                goto done;
            }
            if (test->subtitles && event->event_id == MPV_EVENT_FILE_LOADED) {
                const char *sub[] = {"sub-add", "romfs:/track.srt", "select", NULL};
                if ((result = mpv_command(mpv, sub)) < 0)
                    goto done;
                int64_t sid = -1;
                subtitle_selected = mpv_get_property(mpv, "sid", MPV_FORMAT_INT64, &sid) >= 0 && sid >= 0;
            }
            if (event->event_id == MPV_EVENT_PLAYBACK_RESTART && !video)
                first = nanotime() - began;
        }
        if (video && (mpv_render_context_update(context) & MPV_RENDER_UPDATE_FRAME)) {
            const uint64_t start = nanotime();
            if ((result = mpv_render_context_render(context, target)) < 0)
                break;
            const uint64_t duration = nanotime() - start;
            int64_t width;
            if (mpv_get_property(mpv, "video-params/w", MPV_FORMAT_INT64, &width) >= 0) {
                if (++frames == 1)
                    first = nanotime() - began;
                render_total += duration;
                if (duration > render_max)
                    render_max = duration;
            }
        }
        const uint64_t now = nanotime();
        if (now >= next_sample) {
            next_sample = now + UINT64_C(250000000);
            mpv_get_property(mpv, "frame-drop-count", MPV_FORMAT_INT64, &dropped);
            mpv_get_property(mpv, "decoder-frame-drop-count", MPV_FORMAT_INT64, &decoder_drops);
            if (frames >= 2) {
                // Properties can disappear as EOF unloads the decoder. Retain
                // the last valid observation instead of replacing it with '-'.
                char *current = mpv_get_property_string(mpv, "hwdec-current");
                if (current && current[0]) {
                    mpv_free(hwdec);
                    hwdec = current;
                } else {
                    mpv_free(current);
                }
            }
            if (audio && !ao)
                ao = mpv_get_property_string(mpv, "current-ao");
            if (audio && audio_rate < 0)
                mpv_get_property(mpv, "audio-out-params/samplerate", MPV_FORMAT_INT64, &audio_rate);
        }
        svcSleepThread(2000000);
    }

done:
    elapsed = began ? nanotime() - began : 0;
    double main_cpu = sampled && cpu_ticks(&cpu_end, TickCountInfo_Total)
        ? thread_usage(cpu_start, cpu_end, elapsed) : -1;
    double main_core2 = sampled_core2 && cpu_ticks(&core2_end, TickCountInfo_Core2)
        ? thread_usage(core2_start, core2_end, elapsed) : -1;
    printf("  frames=%d drop=%" PRId64 " hw=%s ao=%s\n", frames, dropped,
           hwdec ? hwdec : "-", ao ? ao : "-");
    if (csv) {
        fprintf(csv, "%s,%s,%dx%d,%s,%s,%s,%s,%d,%d,%" PRId64 ",%" PRId64
            ",%" PRId64 ",%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%d\n",
            test->label, test->clip, test->width, test->height,
            test->hwdec, hwdec ? hwdec : "-", test->audio, ao ? ao : "-",
            subtitle_selected, frames, dropped, decoder_drops, audio_rate, first / 1e6,
            elapsed / 1e6, frames ? render_total / 1e6 / frames : 0,
            render_max / 1e6, main_cpu, main_core2, end_reason, result);
        fflush(csv);
    }
    mpv_free(hwdec);
    mpv_free(ao);
    if (context)
        mpv_render_context_free(context);
    if (mpv)
        mpv_terminate_destroy(mpv);
    free(pixels);
    consoleUpdate(NULL);
}

int main(void)
{
    consoleInit(NULL);
    if (R_SUCCEEDED(romfsInit())) {
        diagnostic = fopen("sdmc:/switch/jellyfin_nx_playback_bench.log", "w");
        if (diagnostic) {
            fprintf(diagnostic, "applet_type=%d\n", appletGetAppletType());
            enum AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
            while ((type = av_hwdevice_iterate_types(type)) != AV_HWDEVICE_TYPE_NONE)
                fprintf(diagnostic, "hwdevice=%s\n", av_hwdevice_get_type_name(type));
            fflush(diagnostic);
        }
        FILE *csv = fopen("sdmc:/switch/jellyfin_nx_playback_bench.csv", "w");
        if (csv)
            fputs("case,clip,render_size,requested_hwdec,hwdec,requested_audio,ao,"
                "subtitle_selected,frames,vo_drops,decoder_drops,audio_hz,first_ms,elapsed_ms,"
                "render_mean_ms,render_max_ms,main_cpu_pct,main_core2_pct,end_reason,mpv_result\n", csv);
        else
            puts("Cannot write CSV; console results only.");
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]) && appletMainLoop(); ++i) {
            puts(cases[i].label);
            consoleUpdate(NULL);
            play(&cases[i], csv);
        }
        if (csv) {
            fclose(csv);
            puts("CSV: /switch/jellyfin_nx_playback_bench.csv");
        }
        if (diagnostic)
            fclose(diagnostic);
        romfsExit();
    } else {
        puts("Could not mount benchmark media.");
    }
    puts("Press + to exit.");
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
    return 0;
}
