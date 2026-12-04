// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

// Private ABI for the pinned mpv 0.39.0 render-backend extension.
#define JF_MPV_DEKO_TARGET 1001
enum JfPixelFormat { JF_YUV420P, JF_NV12, JF_YUV420P10, JF_P010 };
enum JfColorTransfer { JF_TRANSFER_SDR = 0, JF_TRANSFER_PQ = 1, JF_TRANSFER_HLG = 2 };
struct JfVideoFrame {
    const unsigned char *planes[3];
    int strides[3];
    int width, height, format, rotation;
    int source[4], destination[4];
    int matrix; // 601, 709 or 2020
    int full_range;
    float chroma_x, chroma_y; // sample location relative to centered chroma
    int transfer; // JfColorTransfer; zero-initialized frames retain SDR behavior
    float gamut[9]; // row-major linear source RGB -> BT.709; used only for HDR
    float peak_nits; // source content peak; 1000 nits when HDR metadata is absent
    // Borrowed AVBufferRef pointers; renderer takes its own references for
    // cached mappings and in-flight decoding surfaces. No CPU plane reads.
    void *storage;
    uint32_t storage_size, offsets[2];
    void *allocation_ref, *frame_ref, *frames_ref;
};
struct JfSubtitle {
    const unsigned char *pixels;
    int stride, width, height, x, y, display_width, display_height;
    int bgra; // otherwise libass A8 with RRGGBB(inverse alpha) color
    uint32_t color;
};
struct JfDekoTarget {
    void *user;
    int (*begin)(void *, const struct JfVideoFrame *);
    int (*subtitle)(void *, const struct JfSubtitle *);
    int (*end)(void *);
};
