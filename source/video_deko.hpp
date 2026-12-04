// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mpv_deko_bridge.h"
#include <memory>
#include <vector>
namespace aurore { class Image; }
struct VideoDekoStats {
    unsigned long frames = 0, mappingCreates = 0, mappingHits = 0;
    unsigned long long waitUs = 0, importUs = 0, submitUs = 0;
};

class VideoDeko {
public:
    VideoDeko(aurore::Image& picture, int width, int height);
    ~VideoDeko();
    JfDekoTarget& target();
    unsigned long subtitleParts() const;
    unsigned long sharedFrames() const;
    VideoDekoStats stats() const;
#ifdef JELLYFIN_NX_MEMORY_PROBE
    static void failConstructionAfterSlot(int slot);
    static unsigned liveImports();
#endif
    // Synchronous GPU readback for the hardware pixel-correctness probe only.
    std::vector<unsigned char> readPixels();
    std::vector<unsigned char> readUploadedPlane(unsigned index);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
