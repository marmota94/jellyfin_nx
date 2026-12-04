// SPDX-License-Identifier: GPL-3.0-or-later
// Included after libmpv_sw.c's private state declaration.
#include "mpv_deko_bridge.h"
#include "video/fmt-conversion.h"
#include "video/hwdec.h"
#include <switch.h>
#include <libavutil/hwcontext_nvtegra.h>
#include <math.h>

static int jf_device_init(struct render_backend *ctx)
{
    struct priv *p = ctx->priv;
    ctx->hwdec_devs = hwdec_devices_create();
    p->hwdevice.driver_name = "deko3d-nvtegra";
    p->hwdevice.hw_imgfmt = pixfmt2imgfmt(AV_PIX_FMT_NVTEGRA);
    // Failure leaves software decoding available.
    if (av_hwdevice_ctx_create(&p->hwdevice.av_device_ref,
                              AV_HWDEVICE_TYPE_NVTEGRA, NULL, NULL, 0) >= 0)
        hwdec_devices_add(ctx->hwdec_devs, &p->hwdevice);
    return 0;
}

static void jf_device_destroy(struct render_backend *ctx)
{
    struct priv *p = ctx->priv;
    if (ctx->hwdec_devs) {
        hwdec_devices_remove(ctx->hwdec_devs, &p->hwdevice);
        hwdec_devices_destroy(ctx->hwdec_devs);
        ctx->hwdec_devs = NULL;
    }
    av_buffer_unref(&p->hwdevice.av_device_ref);
}

static int jf_format(int imgfmt)
{
    switch (imgfmt2pixfmt(imgfmt)) {
    case AV_PIX_FMT_YUV420P: return JF_YUV420P;
    case AV_PIX_FMT_NV12: return JF_NV12;
    case AV_PIX_FMT_YUV420P10LE: return JF_YUV420P10;
    case AV_PIX_FMT_P010LE: return JF_P010;
    default: return -1;
    }
}

struct jf_osd_context { struct JfDekoTarget *target; int result; };
static void jf_subtitle(void *opaque, struct sub_bitmaps *bitmaps)
{
    struct jf_osd_context *context = opaque;
    for (int i = 0; i < bitmaps->num_parts && context->result >= 0; ++i) {
        struct sub_bitmap *part = &bitmaps->parts[i];
        if (part->w <= 0 || part->h <= 0 || part->dw <= 0 || part->dh <= 0)
            continue;
        struct JfSubtitle subtitle = {
            .pixels = part->bitmap, .stride = part->stride,
            .width = part->w, .height = part->h,
            .x = part->x, .y = part->y,
            .display_width = part->dw, .display_height = part->dh,
            .bgra = bitmaps->format == SUBBITMAP_BGRA,
            .color = part->libass.color,
        };
        context->result = context->target->subtitle(context->target->user, &subtitle);
    }
}

static int jf_render(struct render_backend *ctx, mpv_render_param *params,
                     struct vo_frame *frame)
{
    struct priv *p = ctx->priv;
    struct JfDekoTarget *target = get_mpv_render_param(params,
        (mpv_render_param_type)JF_MPV_DEKO_TARGET, NULL);
    if (!target || !target->begin || !target->subtitle || !target->end)
        return MPV_ERROR_INVALID_PARAMETER;
    struct mp_image *image = frame->current;
    struct JfVideoFrame video = {0};
    if (image) {
        const bool hardware = imgfmt2pixfmt(image->imgfmt) == AV_PIX_FMT_NVTEGRA;
        video.format = jf_format(hardware ? image->params.hw_subfmt : image->imgfmt);
        if (video.format < 0)
            return MPV_ERROR_UNSUPPORTED;
        video.width = image->w;
        video.height = image->h;
        video.rotation = image->params.rotate;
        video.matrix = image->params.repr.sys == PL_COLOR_SYSTEM_BT_601 ? 601 :
                       image->params.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC ? 2020 : 709;
        video.full_range = image->params.repr.levels == PL_COLOR_LEVELS_FULL;
        pl_chroma_location_offset(image->params.chroma_location, &video.chroma_x, &video.chroma_y);
        video.gamut[0] = video.gamut[4] = video.gamut[8] = 1.0f;
        video.transfer = image->params.color.transfer == PL_COLOR_TRC_PQ ? JF_TRANSFER_PQ :
                         image->params.color.transfer == PL_COLOR_TRC_HLG ? JF_TRANSFER_HLG : JF_TRANSFER_SDR;
        if (video.transfer != JF_TRANSFER_SDR) {
            enum pl_color_primaries primaries = image->params.color.primaries;
            // Missing tagging follows the YUV matrix rather than treating all
            // ten-bit video as BT.2020 or HDR.
            if (primaries <= PL_COLOR_PRIM_UNKNOWN || primaries >= PL_COLOR_PRIM_COUNT)
                primaries = video.matrix == 2020 ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709;
            const pl_matrix3x3 gamut = pl_get_color_mapping_matrix(
                pl_raw_primaries_get(primaries), pl_raw_primaries_get(PL_COLOR_PRIM_BT_709),
                PL_INTENT_RELATIVE_COLORIMETRIC);
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 3; ++col)
                    video.gamut[row * 3 + col] = gamut.m[row][col];
            float peak = image->params.color.hdr.max_cll;
            if (!isfinite(peak) || peak <= 0.0f)
                peak = image->params.color.hdr.max_luma;
            if (!isfinite(peak) || peak <= 0.0f)
                peak = PL_COLOR_HLG_PEAK;
            video.peak_nits = fminf(fmaxf(peak, PL_COLOR_SDR_WHITE), 10000.0f);
        }
        for (int i = 0; i < 3; ++i) {
            video.planes[i] = image->planes[i];
            video.strides[i] = image->stride[i];
        }
        if (hardware) {
            if ((video.format != JF_NV12 && video.format != JF_P010) || !image->bufs[0])
                return MPV_ERROR_UNSUPPORTED;
            AVNVTegraFrame *nvframe = (void *)image->bufs[0]->data;
            AVNVTegraMap *map = (void *)nvframe->map_ref->data;
            if (map->is_linear || !map->map.cpu_addr)
                return MPV_ERROR_UNSUPPORTED;
            video.storage = map->map.cpu_addr;
            video.storage_size = map->map.size;
            video.allocation_ref = nvframe->map_ref;
            video.frame_ref = image->bufs[0];
            video.frames_ref = image->hwctx;
            for (int i = 0; i < 2; ++i) {
                uintptr_t base = (uintptr_t)video.storage;
                uintptr_t plane = (uintptr_t)image->planes[i];
                if (plane < base || plane - base >= video.storage_size)
                    return MPV_ERROR_UNSUPPORTED;
                video.offsets[i] = plane - base;
                video.planes[i] = NULL;
            }
        }
        video.source[0] = p->src_rc.x0; video.source[1] = p->src_rc.y0;
        video.source[2] = p->src_rc.x1; video.source[3] = p->src_rc.y1;
        video.destination[0] = p->dst_rc.x0; video.destination[1] = p->dst_rc.y0;
        video.destination[2] = p->dst_rc.x1; video.destination[3] = p->dst_rc.y1;
    }
    int result = target->begin(target->user, image ? &video : NULL);
    if (result < 0)
        return result;
    struct jf_osd_context osd = {target, 0};
    if (p->osd) {
        const bool formats[SUBBITMAP_COUNT] = {
            [SUBBITMAP_LIBASS] = true, [SUBBITMAP_BGRA] = true,
        };
        osd_draw(p->osd, p->osd_rc, image ? image->pts : 0, 0,
                 formats, jf_subtitle, &osd);
    }
    result = target->end(target->user);
    return osd.result < 0 ? osd.result : result;
}
