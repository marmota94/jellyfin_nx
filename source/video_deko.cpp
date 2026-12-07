// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_deko.hpp"
#include "diagnostics.hpp"
#include <aurore.hpp>
#include <aurore/platforms/switch/switch_video.hpp>
#include <mpv/client.h>
#include <nanovg/dk_renderer.hpp>
#include <nanovg/framework/CShader.h>
#include "video_shaders.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <stdexcept>
#include <chrono>
#include <optional>
extern "C" {
#include <libavutil/buffer.h>
}

namespace {
#ifdef JELLYFIN_NX_MEMORY_PROBE
int failConstructionSlot=-1;
unsigned liveImportCount=0;
#endif
struct alignas(16) Params {
    std::array<float,4> destination{}, source{}, row0{}, row1{}, row2{}, bias{}, color{};
    std::array<int,4> options{};
    std::array<float,4> chromaScaleOffset{}, gamut0{}, gamut1{}, gamut2{}, hdr{};
};
static_assert(sizeof(Params) == 208);
}

struct VideoDeko::Impl {
    static constexpr unsigned MaxTextures = 1024;
    aurore::Image& picture;
    aurore::SwitchVideoContext& video;
    dk::Device device;
    dk::UniqueQueue queue;
    CMemPool images, data, code;
    CShader vertex, fragment, fragmentNv12, fragmentAss, fragmentBgra;
    CMemPool::Handle samplerMemory, invalidateMemory;
    dk::UniqueCmdBuf invalidate;
    DkCmdList invalidateList{};
    int width, height;
    bool recording = false;
    unsigned used = 0;
    unsigned long subtitleCount = 0;
    unsigned long sharedCount = 0;
    VideoDekoStats metrics;
    using Clock = std::chrono::steady_clock;
    static unsigned long long micros(Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
    }
    struct Import {
        AVBufferRef *allocation = nullptr, *context = nullptr;
        dk::UniqueMemBlock memory;
        ~Import() {
#ifdef JELLYFIN_NX_MEMORY_PROBE
            if (memory) --liveImportCount;
#endif
            memory={}; av_buffer_unref(&allocation); av_buffer_unref(&context);
        }
    };
    std::vector<std::shared_ptr<Import>> imports;
    struct Texture {
        dk::Image image;
        CMemPool::Handle memory, upload;
        int width = 0, height = 0, bytes = 0;
        DkImageFormat format = DkImageFormat_None;
        ~Texture() { upload.destroy(); memory.destroy(); }
    };
    struct Frame {
        dk::UniqueCmdBuf commands;
        CMemPool::Handle commandMemory, descriptors, uniformMemory, outputMemory;
        dk::Image output;
        dk::Fence ready{}, consumed{};
        bool submitted=false, displayed=false;
        int texture=0;
        AVBufferRef *decoderFrame=nullptr;
        std::shared_ptr<Import> imported;
        std::vector<std::unique_ptr<Texture>> textures;
        ~Frame() {
            // Also runs when a later slot allocation or subscription throws
            // during Impl construction (when ~Impl itself will not run).
            if (texture) nvgDeleteImage(aurore::Application::getNVGContext(),texture);
            av_buffer_unref(&decoderFrame); imported.reset(); textures.clear();
            commands={}; outputMemory.destroy(); uniformMemory.destroy();
            descriptors.destroy(); commandMemory.destroy();
        }
    };
    std::array<std::unique_ptr<Frame>,3> frames;
    unsigned slot=2;
    Frame* shown=nullptr;
    std::optional<aurore::VoidEvent::Subscription> postFrame;
    Frame& active() { return *frames[slot]; }
    void retire(Frame& frame) {
        if (frame.submitted && frame.ready.wait()!=DkResult_Success)
            throw std::runtime_error("video GPU fence failed");
        av_buffer_unref(&frame.decoderFrame);
        frame.imported.reset();
    }
    JfDekoTarget callbacks;

    Impl(aurore::Image& image, int w, int h)
        : picture(image), video(*dynamic_cast<aurore::SwitchVideoContext*>(
              aurore::Application::getPlatform()->getVideoContext())),
          device(video.getDeko3dDevice()),
          queue(dk::QueueMaker{device}.setFlags(DkQueueFlags_Graphics).create()),
          images(device, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image),
          data(device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached),
          code(device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code),
          width(w), height(h)
    {
        if (!queue || width <= 0 || height <= 0)
            throw std::runtime_error("deko3d video initialization failed");
        samplerMemory = data.allocate(sizeof(DkSamplerDescriptor), DK_MEMBLOCK_ALIGNMENT);
        invalidateMemory = data.allocate(DK_MEMBLOCK_ALIGNMENT);
        invalidate=dk::CmdBufMaker{device}.create();
        if (!samplerMemory || !invalidateMemory || !invalidate)
            throw std::runtime_error("deko3d video buffer allocation failed");
        invalidate.addMemory(invalidateMemory.getMemBlock(),invalidateMemory.getOffset(),invalidateMemory.getSize());
        invalidate.barrier(DkBarrier_Full,DkInvalidateFlags_Image);
        invalidateList=invalidate.finishList();
        if (!vertex.loadFromMemory(code, video_vert, sizeof(video_vert)) ||
            !fragment.loadFromMemory(code, video_frag, sizeof(video_frag)) ||
            !fragmentNv12.loadFromMemory(code,video_nv12,sizeof(video_nv12)) ||
            !fragmentAss.loadFromMemory(code,video_ass,sizeof(video_ass)) ||
            !fragmentBgra.loadFromMemory(code,video_bgra,sizeof(video_bgra)))
            throw std::runtime_error("deko3d video shader initialization failed");
        dk::Sampler sampler;
        sampler.setFilter(DkFilter_Linear, DkFilter_Linear);
        sampler.setWrapMode(DkWrapMode_ClampToEdge, DkWrapMode_ClampToEdge, DkWrapMode_ClampToEdge);
        dk::SamplerDescriptor sd;
        sd.initialize(sampler);
        std::memcpy(samplerMemory.getCpuAddr(), &sd, sizeof(sd));
        dk::ImageLayout layout;
        dk::ImageLayoutMaker{device}.setDimensions(width,height).setFormat(DkImageFormat_RGBA8_Unorm)
            .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine).initialize(layout);
        auto* context = static_cast<DKNVGcontext*>(nvgInternalParams(aurore::Application::getNVGContext())->userPtr);
        for (auto& item:frames) {
            item=std::make_unique<Frame>(); auto& f=*item;
            f.commands=dk::CmdBufMaker{device}.create();
            f.commandMemory=data.allocate(4*1024*1024);
            f.descriptors=data.allocate(MaxTextures*sizeof(DkImageDescriptor),DK_MEMBLOCK_ALIGNMENT);
            f.uniformMemory=data.allocate(256,DK_UNIFORM_BUF_ALIGNMENT);
            f.outputMemory=images.allocate(layout.getSize(),layout.getAlignment());
            if (!f.commands || !f.commandMemory || !f.descriptors || !f.uniformMemory || !f.outputMemory)
                throw std::runtime_error("video frame allocation failed");
            f.commands.addMemory(f.commandMemory.getMemBlock(),f.commandMemory.getOffset(),f.commandMemory.getSize());
            f.output.initialize(layout,f.outputMemory.getMemBlock(),f.outputMemory.getOffset());
            f.texture=context->renderer->CreateExternalTexture(f.output,width,height);
#ifdef JELLYFIN_NX_MEMORY_PROBE
            if (failConstructionSlot==static_cast<int>(&item-&frames[0]))
                throw std::runtime_error("injected construction failure");
#endif
        }
        // A slot owns its wrapper; switching the picture must not delete it.
        picture.clear(); picture.setFreeTexture(false);
        postFrame=aurore::Application::getPostFrameEvent()->subscribe([this] {
            if (!shown) return;
            video.getQueue().signalFence(shown->consumed,true);
            video.getQueue().flush();
            shown->displayed=true;
        });
        callbacks = {this,
            [](void* self, const JfVideoFrame* frame) { return static_cast<Impl*>(self)->guard([&]{static_cast<Impl*>(self)->begin(frame);}); },
            [](void* self, const JfSubtitle* sub) { return static_cast<Impl*>(self)->guard([&]{static_cast<Impl*>(self)->subtitle(*sub);}); },
            [](void* self) { return static_cast<Impl*>(self)->guard([&]{static_cast<Impl*>(self)->end();}); }};
    }

    ~Impl() {
        if (postFrame) aurore::Application::getPostFrameEvent()->unsubscribe(*postFrame);
        queue.waitIdle();
        video.getQueue().waitIdle();
        picture.clear();
        for (auto& f:frames) f.reset();
        imports.clear(); invalidate={}; invalidateMemory.destroy(); samplerMemory.destroy();
    }

    template<class F> int guard(F&& f) {
        try { f(); return 0; }
        catch (const std::exception& error) {
            diagnostics::log("video", "deko_render_failed");
            std::fprintf(stderr,"deko3d: %s\n",error.what());
            queue.waitIdle();
            if (recording) { active().commands.clear(); recording = false; }
            av_buffer_unref(&active().decoderFrame); active().imported.reset();
            return MPV_ERROR_GENERIC;
        }
    }

    unsigned upload(const unsigned char* source, int stride, int w, int h, DkImageFormat format, int bytes) {
        auto& f=active(); auto& textures=f.textures; auto& commands=f.commands; auto& descriptors=f.descriptors;
        if (!source || w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
            std::abs(static_cast<long long>(stride)) < static_cast<long long>(w)*bytes || used >= MaxTextures)
            throw std::runtime_error("invalid video plane");
        const unsigned index = used++;
        while (textures.size() <= index) textures.push_back(std::make_unique<Texture>());
        auto& texture = *textures[index];
        if (!texture.memory || !texture.upload || texture.width != w || texture.height != h || texture.format != format) {
            texture.memory.destroy(); texture.upload.destroy();
            texture.width = texture.height = texture.bytes = 0;
            texture.format = DkImageFormat_None;
            dk::ImageLayout layout;
            dk::ImageLayoutMaker{device}.setDimensions(w,h).setFormat(format).initialize(layout);
            texture.memory = images.allocate(layout.getSize(), layout.getAlignment());
            if (texture.memory)
                texture.upload = data.allocate(static_cast<unsigned>(w*h*bytes), DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
            if (!texture.upload) {
                texture.memory.destroy();
                throw std::runtime_error("video plane allocation failed");
            }
            texture.image.initialize(layout, texture.memory.getMemBlock(), texture.memory.getOffset());
            texture.width = w; texture.height = h; texture.format = format; texture.bytes = bytes;
        }
        auto* target = static_cast<unsigned char*>(texture.upload.getCpuAddr());
        for (int y=0; y<h; ++y)
            std::memcpy(target + static_cast<size_t>(y)*w*bytes, source + static_cast<ptrdiff_t>(y)*stride, w*bytes);
        dk::ImageDescriptor descriptor;
        descriptor.initialize(texture.image);
        std::memcpy(static_cast<unsigned char*>(descriptors.getCpuAddr()) + index*sizeof(descriptor), &descriptor, sizeof(descriptor));
        commands.copyBufferToImage({texture.upload.getGpuAddr()}, dk::ImageView{texture.image},
                                  {0,0,0,static_cast<unsigned>(w),static_cast<unsigned>(h),1});
        return index;
    }

    std::array<unsigned,3> import(const JfVideoFrame& frame, bool high) {
        auto& f=active(); auto& descriptors=f.descriptors;
        if ((frame.format != JF_NV12 && frame.format != JF_P010) ||
            !frame.storage_size || frame.storage_size % DK_MEMBLOCK_ALIGNMENT ||
            reinterpret_cast<uintptr_t>(frame.storage) % DK_MEMBLOCK_ALIGNMENT ||
            !frame.allocation_ref || !frame.frames_ref || !frame.frame_ref)
            throw std::runtime_error("invalid NVTEGRA allocation");
        // CPU cacheability must match FFmpeg's allocation. This maps the same
        // physical pages into deko3d; setStorage does not copy or own them.
        auto* allocation=static_cast<AVBufferRef*>(frame.allocation_ref);
        for (const auto& cached:imports) if (cached->allocation->buffer==allocation->buffer) {
            f.imported=cached; ++metrics.mappingHits; break;
        }
        if (!f.imported) {
            auto cached=std::make_shared<Import>();
            cached->allocation=av_buffer_ref(allocation);
            cached->context=av_buffer_ref(static_cast<AVBufferRef*>(frame.frames_ref));
            if (!cached->allocation || !cached->context) throw std::runtime_error("NVTEGRA reference failed");
            cached->memory=dk::MemBlockMaker{device,frame.storage_size}
                .setFlags(DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
                .setStorage(frame.storage).create();
            if (!cached->memory) throw std::runtime_error("NVTEGRA import failed");
#ifdef JELLYFIN_NX_MEMORY_PROBE
            ++liveImportCount;
#endif
            // Bounded across seeks/reloads/resolution changes. In-flight slots
            // retain evicted entries until their video-read fence completes.
            if (imports.size()==32) imports.erase(imports.begin());
            imports.push_back(cached); f.imported=std::move(cached); ++metrics.mappingCreates;
        }
        f.decoderFrame=av_buffer_ref(static_cast<AVBufferRef*>(frame.frame_ref));
        if (!f.decoderFrame) throw std::runtime_error("NVTEGRA frame reference failed");
        std::array<dk::Image,2> sharedImages;
        for (unsigned i=0;i<2;++i) {
            const unsigned bytes=(high?2:1)*(i?2:1);
            if (frame.strides[i]<=0 || frame.strides[i]%64 || frame.strides[i]%bytes)
                throw std::runtime_error("invalid NVTEGRA stride");
            const unsigned w=frame.strides[i]/bytes, h=i?(frame.height+1)/2:frame.height;
            if (w < static_cast<unsigned>(i?(frame.width+1)/2:frame.width) || w>8192 || h>8192 || !h)
                throw std::runtime_error("invalid NVTEGRA dimensions");
            dk::ImageLayout layout;
            dk::ImageLayoutMaker{device}.setDimensions(w,h)
                .setFormat(i?(high?DkImageFormat_RG16_Unorm:DkImageFormat_RG8_Unorm):
                             (high?DkImageFormat_R16_Unorm:DkImageFormat_R8_Unorm))
                .setFlags(DkImageFlags_CustomTileSize).setTileSize(DkTileSize_TwoGobs).initialize(layout);
            if (frame.offsets[i]%layout.getAlignment() || frame.offsets[i]>frame.storage_size ||
                layout.getSize()>frame.storage_size-frame.offsets[i])
                throw std::runtime_error("invalid NVTEGRA plane bounds");
            sharedImages[i].initialize(layout,f.imported->memory,frame.offsets[i]);
            dk::ImageDescriptor descriptor;
            descriptor.initialize(sharedImages[i]);
            std::memcpy(static_cast<unsigned char*>(descriptors.getCpuAddr())+i*sizeof(descriptor),&descriptor,sizeof(descriptor));
        }
        used=2;
        ++sharedCount;
        if (sharedCount==1) diagnostics::log("video","nvtegra_shared_input");
        return {0,1,1};
    }

    void draw(const Params& params, std::array<unsigned,3> slots, bool blend) {
        auto& commands=active().commands; auto& uniformMemory=active().uniformMemory;
        const auto& shader=params.options[1]==1?fragmentAss:params.options[1]==2?fragmentBgra:
                           params.options[0]?fragmentNv12:fragment;
        commands.bindShaders(DkStageFlag_Fragment,{shader});
        commands.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
        commands.pushConstants(uniformMemory.getGpuAddr(), uniformMemory.getSize(), 0, sizeof(params), &params);
        commands.bindUniformBuffer(DkStage_Vertex,0,uniformMemory.getGpuAddr(),uniformMemory.getSize());
        commands.bindUniformBuffer(DkStage_Fragment,0,uniformMemory.getGpuAddr(),uniformMemory.getSize());
        commands.bindColorState(dk::ColorState{}.setBlendEnable(0,blend));
        commands.bindBlendStates(0, {dk::BlendState{}.setFactors(DkBlendFactor_One,DkBlendFactor_InvSrcAlpha,
                                                             DkBlendFactor_One,DkBlendFactor_InvSrcAlpha)});
        std::array<DkResHandle,3> handles{};
        for (unsigned i=0;i<3;++i) handles[i]=dkMakeTextureHandle(slots[i],0);
        commands.bindTextures(DkStage_Fragment,0,handles);
        commands.draw(DkPrimitive_Triangles,6,1,0,0);
    }

    void begin(const JfVideoFrame* frame) {
        slot=(slot+1)%frames.size();
        const auto waited=Clock::now(); retire(active()); metrics.waitUs+=micros(waited);
        auto& f=active(); auto& commands=f.commands; auto& descriptors=f.descriptors; auto& output=f.output;
        commands.clear(); used=0; recording=true;
        dk::ImageView target{output};
        commands.bindRenderTargets(&target);
        commands.setViewports(0, {{0,0,static_cast<float>(width),static_cast<float>(height),0,1}});
        commands.setScissors(0, {{0,0,static_cast<unsigned>(width),static_cast<unsigned>(height)}});
        commands.bindRasterizerState(dk::RasterizerState{}.setCullMode(DkFace_None));
        commands.bindDepthStencilState(dk::DepthStencilState{}.setDepthTestEnable(false).setDepthWriteEnable(false));
        commands.bindMultisampleState(dk::MultisampleState{});
        commands.bindColorWriteState(dk::ColorWriteState{});
        commands.bindShaders(DkStageFlag_GraphicsMask, {vertex,fragment});
        commands.bindImageDescriptorSet(descriptors.getGpuAddr(),MaxTextures);
        commands.bindSamplerDescriptorSet(samplerMemory.getGpuAddr(),1);
        commands.clearColor(0,DkColorMask_RGBA,0,0,0,1);
        if (!frame) return;
        const bool high=frame->format==JF_YUV420P10 || frame->format==JF_P010;
        const bool interleaved=frame->format==JF_NV12 || frame->format==JF_P010;
        const int bytes=high?2:1;
        std::array<unsigned,3> slots{};
        if (frame->storage) {
            const auto imported=Clock::now();
            slots=import(*frame,high);
            metrics.importUs+=micros(imported);
            // NVDEC writes through a different engine. Recycled decoder pages
            // may still have old lines in the graphics L2/texture caches.
            commands.barrier(DkBarrier_Full,DkInvalidateFlags_L2Cache | DkInvalidateFlags_Image);
        } else {
        slots[0]=upload(frame->planes[0],frame->strides[0],frame->width,frame->height,
                        high?DkImageFormat_R16_Unorm:DkImageFormat_R8_Unorm,bytes);
        slots[1]=upload(frame->planes[1],frame->strides[1],(frame->width+1)/2,(frame->height+1)/2,
                        interleaved?(high?DkImageFormat_RG16_Unorm:DkImageFormat_RG8_Unorm):
                                    (high?DkImageFormat_R16_Unorm:DkImageFormat_R8_Unorm),bytes*(interleaved?2:1));
        slots[2]=interleaved?slots[1]:upload(frame->planes[2],frame->strides[2],(frame->width+1)/2,(frame->height+1)/2,
                                            high?DkImageFormat_R16_Unorm:DkImageFormat_R8_Unorm,bytes);
        }
        const float lumaWidth=frame->storage?frame->strides[0]/bytes:frame->width;
        Params p{};
        p.destination={float(frame->destination[0])/width,float(frame->destination[1])/height,
                       float(frame->destination[2]-frame->destination[0])/width,float(frame->destination[3]-frame->destination[1])/height};
        p.source={float(frame->source[0])/lumaWidth,float(frame->source[1])/frame->height,
                  float(frame->source[2]-frame->source[0])/lumaWidth,float(frame->source[3]-frame->source[1])/frame->height};
        const float max=high?1023.f:255.f;
        const float ys=frame->full_range?1.f:max/(high?876.f:219.f);
        const float cs=frame->full_range?1.f:max/(high?896.f:224.f);
        p.bias={frame->full_range?0.f:(high?64.f:16.f)/max,(high?512.f:128.f)/max,(high?512.f:128.f)/max,
                high?65535.f/(1023.f*(frame->format==JF_P010?64.f:1.f)):1.f};
        const float kr=frame->matrix==601?.299f:frame->matrix==2020?.2627f:.2126f;
        const float kb=frame->matrix==601?.114f:frame->matrix==2020?.0593f:.0722f;
        const float kg=1.f-kr-kb;
        p.row0={ys,0,2.f*(1.f-kr)*cs,0};
        p.row1={ys,-2.f*kb*(1.f-kb)/kg*cs,-2.f*kr*(1.f-kr)/kg*cs,0};
        p.row2={ys,2.f*(1.f-kb)*cs,0,0};
        p.options={interleaved?1:0,0,frame->rotation,0};
        const float chromaWidth=frame->storage?frame->strides[1]/(bytes*2):(frame->width+1)/2, chromaHeight=(frame->height+1)/2;
        p.chromaScaleOffset={lumaWidth/(2*chromaWidth),frame->height/(2*chromaHeight),
                            -frame->chroma_x/(2*chromaWidth),-frame->chroma_y/(2*chromaHeight)};
        p.gamut0={frame->gamut[0],frame->gamut[1],frame->gamut[2],0};
        p.gamut1={frame->gamut[3],frame->gamut[4],frame->gamut[5],0};
        p.gamut2={frame->gamut[6],frame->gamut[7],frame->gamut[8],0};
        p.hdr={float(frame->transfer),std::clamp(frame->peak_nits,203.f,10000.f),0,0};
        draw(p,slots,false);
    }

    void subtitle(const JfSubtitle& sub) {
        if (!recording) throw std::runtime_error("video frame not begun");
        ++subtitleCount;
        const auto slot=upload(sub.pixels,sub.stride,sub.width,sub.height,
                               sub.bgra?DkImageFormat_RGBA8_Unorm:DkImageFormat_R8_Unorm,sub.bgra?4:1);
        Params p{};
        p.destination={float(sub.x)/width,float(sub.y)/height,float(sub.display_width)/width,float(sub.display_height)/height};
        p.source={0,0,1,1};
        p.color={float((sub.color>>24)&255)/255,float((sub.color>>16)&255)/255,
                 float((sub.color>>8)&255)/255,1.f-float(sub.color&255)/255};
        p.options={0,sub.bgra?2:1,0,0};
        draw(p,{slot,slot,slot},true);
    }

    void end() {
        if (!recording) throw std::runtime_error("video frame not begun");
        const auto submitted=Clock::now(); auto& f=active(); auto& commands=f.commands;
        commands.barrier(DkBarrier_Full,DkInvalidateFlags_Image);
        // Wait on the GPU for the last UI use of this output; the CPU remains
        // free to prepare subsequent frames. UI fences are emitted post-frame.
        if (f.displayed) queue.waitFence(f.consumed);
        queue.submitCommands(commands.finishList()); queue.signalFence(f.ready,true); queue.flush();
        f.submitted=true;
        video.getQueue().waitFence(f.ready);
        video.getQueue().submitCommands(invalidateList);
        shown=&f; picture.innerSetImage(f.texture);
        recording=false; ++metrics.frames; metrics.submitUs+=micros(submitted);
    }
};

VideoDeko::VideoDeko(aurore::Image& picture,int width,int height) : impl(std::make_unique<Impl>(picture,width,height)) {}
VideoDeko::~VideoDeko()=default;
JfDekoTarget& VideoDeko::target() { return impl->callbacks; }
unsigned long VideoDeko::subtitleParts() const { return impl->subtitleCount; }
unsigned long VideoDeko::sharedFrames() const { return impl->sharedCount; }
VideoDekoStats VideoDeko::stats() const { return impl->metrics; }
#ifdef JELLYFIN_NX_MEMORY_PROBE
void VideoDeko::failConstructionAfterSlot(int slot) { failConstructionSlot=slot; }
unsigned VideoDeko::liveImports() { return liveImportCount; }
#endif
std::vector<unsigned char> VideoDeko::readPixels() {
    auto& p=*impl;
    p.retire(p.active()); auto& f=p.active();
    auto memory=p.data.allocate(p.width*p.height*4,DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
    if (!memory) throw std::runtime_error("video readback allocation failed");
    f.commands.clear();
    f.commands.copyImageToBuffer(dk::ImageView{f.output},{0,0,0,static_cast<unsigned>(p.width),static_cast<unsigned>(p.height),1},
                                {memory.getGpuAddr()});
    p.queue.submitCommands(f.commands.finishList()); p.queue.signalFence(f.ready,true); p.queue.flush();
    if (f.ready.wait()!=DkResult_Success) throw std::runtime_error("readback fence failed");
    std::vector<unsigned char> result(p.width*p.height*4);
    std::memcpy(result.data(),memory.getCpuAddr(),result.size()); memory.destroy();
    return result;
}
std::vector<unsigned char> VideoDeko::readUploadedPlane(unsigned index) {
    auto& p=*impl;
    p.retire(p.active()); auto& f=p.active();
    if(index>=f.textures.size()) throw std::runtime_error("invalid video plane readback");
    auto& texture=*f.textures[index];
    if (!texture.memory || !texture.upload) throw std::runtime_error("invalid video plane readback");
    auto memory=p.data.allocate(texture.width*texture.height*texture.bytes,DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
    if(!memory) throw std::runtime_error("plane readback allocation failed");
    f.commands.clear();
    f.commands.copyImageToBuffer(dk::ImageView{texture.image},
        {0,0,0,static_cast<unsigned>(texture.width),static_cast<unsigned>(texture.height),1},{memory.getGpuAddr()});
    p.queue.submitCommands(f.commands.finishList()); p.queue.signalFence(f.ready,true); p.queue.flush();
    if (f.ready.wait()!=DkResult_Success) throw std::runtime_error("plane readback fence failed");
    std::vector<unsigned char> result(texture.width*texture.height*texture.bytes);
    std::memcpy(result.data(),memory.getCpuAddr(),result.size());memory.destroy();return result;
}
