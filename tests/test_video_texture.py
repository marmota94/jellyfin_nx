#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual texture upload with host-side GPU allocation fakes."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "source/video_deko.cpp").read_text()
texture = source[source.index("    struct Texture {"):source.index("    struct Frame {")]
upload = source[source.index("    unsigned upload("):source.index("    std::array<unsigned,3> import(")]

program = r'''
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

enum DkImageFormat { DkImageFormat_None, DkImageFormat_R8_Unorm };
constexpr int DK_IMAGE_LINEAR_STRIDE_ALIGNMENT = 1;

struct Pool {
    struct Handle {
        unsigned char* storage = nullptr;
        explicit operator bool() const { return storage != nullptr; }
        void destroy() { delete[] storage; storage = nullptr; }
        void* getCpuAddr() const { assert(storage); return storage; }
        void* getGpuAddr() const { return getCpuAddr(); }
        void* getMemBlock() const { return getCpuAddr(); }
        int getOffset() const { return 0; }
    };
    bool fail = false;
    int allocations = 0;
    Handle allocate(unsigned size, int) {
        ++allocations;
        return {fail ? nullptr : new unsigned char[size]{}};
    }
};
using CMemPool = Pool;

namespace dk {
struct ImageLayout {
    unsigned getSize() const { return 32; }
    int getAlignment() const { return 1; }
};
struct ImageLayoutMaker {
    explicit ImageLayoutMaker(int) {}
    ImageLayoutMaker& setDimensions(int, int) { return *this; }
    ImageLayoutMaker& setFormat(DkImageFormat) { return *this; }
    void initialize(ImageLayout&) {}
};
struct Image {
    void initialize(ImageLayout&, void*, int) {}
};
struct ImageDescriptor {
    void initialize(Image&) { value = 42; }
    int value;
};
struct ImageView { Image& image; };
}
struct Commands {
    struct Buffer { void* address; };
    struct Area { unsigned x, y, z, w, h, d; };
    void copyBufferToImage(Buffer buffer, dk::ImageView, Area) { assert(buffer.address); }
};
struct Renderer {
''' + texture + r'''
    struct Frame {
        std::vector<std::unique_ptr<Texture>> textures;
        Commands commands;
        CMemPool::Handle descriptors{new unsigned char[sizeof(dk::ImageDescriptor)]};
        ~Frame() { descriptors.destroy(); }
    } frame;
    Frame& active() { return frame; }
    Pool images, data;
    int device = 0;
    unsigned used = 0;
    static constexpr unsigned MaxTextures = 1;
''' + upload + r'''
};

int main() {
    Renderer renderer;
    const unsigned char pixels[16]{7};
    const auto upload = [&](int size) {
        renderer.used = 0;
        return renderer.upload(pixels, 4, size, size, DkImageFormat_R8_Unorm, 1);
    };
    assert(upload(2) == 0);
    auto& texture = *renderer.frame.textures[0];
    for (auto* pool : {&renderer.images, &renderer.data}) {
        pool->fail = true;
        try {
            upload(4);
            assert(false);
        } catch (const std::runtime_error&) {
            assert(!texture.width && !texture.height && !texture.bytes);
            assert(texture.format == DkImageFormat_None);
            assert(!texture.memory && !texture.upload);
        }
        pool->fail = false;
        assert(upload(2) == 0);
    }
    for (auto* handle : {&texture.memory, &texture.upload}) {
        handle->destroy();
        assert(upload(2) == 0);
        assert(texture.memory && texture.upload);
    }
    const int allocations = renderer.images.allocations + renderer.data.allocations;
    assert(upload(2) == 0);
    assert(renderer.images.allocations + renderer.data.allocations == allocations);
}
'''

with tempfile.TemporaryDirectory() as directory:
    cpp, exe = Path(directory) / "texture.cpp", Path(directory) / "texture"
    cpp.write_text(program)
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-no-pie", "-fsanitize=address,undefined",
                    str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
print("PASS: texture upload recovers from either allocation failure and reuses valid buffers")
