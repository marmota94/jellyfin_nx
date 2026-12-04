#!/usr/bin/env python3
"""Build a narrowly scoped backend overlay against a hash-pinned libmpv archive."""
from pathlib import Path
import sys

output = Path(sys.argv[1])
source = (output / "mpv-0.39.0/video/out/libmpv_sw.c").read_text()

def replace(old, new):
    global source
    assert source.count(old) == 1, old
    source = source.replace(old, new)

replace('#include "video/sws_utils.h"', '#include "video/sws_utils.h"\n#include "video/hwdec.h"')
replace("    bool anything_changed;", "    bool anything_changed;\n    bool deko;\n    struct mp_hwdec_ctx hwdevice;")
replace("static int init(", '#include "' + str(Path("tools/mpv-deko3d/backend.inc").resolve()) + '"\n\nstatic int init(')
replace('    if (strcmp(api, MPV_RENDER_API_TYPE_SW) != 0)',
        '    p->deko = strcmp(api, "deko3d") == 0;\n    if (!p->deko && strcmp(api, MPV_RENDER_API_TYPE_SW) != 0)')
replace("    return mp_sws_supports_formats(p->sws, IMGFMT_RGB0, imgfmt);",
        "    return p->deko ? (jf_format(imgfmt) >= 0 || imgfmt2pixfmt(imgfmt) == AV_PIX_FMT_NVTEGRA) : mp_sws_supports_formats(p->sws, IMGFMT_RGB0, imgfmt);")
replace("    p->anything_changed = true;\n\n    return 0;", "    p->anything_changed = true;\n    if (p->deko) jf_device_init(ctx);\n\n    return 0;")
replace("    // nop\n}", "    jf_device_destroy(ctx);\n}")
replace('    int *sz = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_SIZE, NULL);\n    char *fmt',
        '    if (p->deko)\n        return jf_render(ctx, params, frame);\n\n    int *sz = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_SIZE, NULL);\n    char *fmt')
(output / "libmpv_sw.c").write_text(source)
# The overlaid translation unit uses no platform feature-dependent code except
# POSIX threading. The original archive is hash-pinned to its Switch build;
# all private structures come from the exact upstream 0.39.0 headers.
(output / "config.h").write_text("#define HAVE_POSIX 1\n#define HAVE_WIN32_THREADS 0\n")
