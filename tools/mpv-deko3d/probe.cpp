// SPDX-License-Identifier: GPL-3.0-or-later
#include <aurore.hpp>
#include <switch.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <nanovg/dk_renderer.hpp>
#include <nlohmann/json.hpp>
#include "video_deko.hpp"
#include "video_player.hpp"
#include <curl/curl.h>
#include <netinet/in.h>
#define CLIENT_STATE_ROOT "sdmc:/switch/jellyfin_nx/feature-probe-state"
#include "client_state.hpp"
#include "diagnostics.hpp"
#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace aurore;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
static FILE* results;
static FILE* messages;
static int failures;
static Label* heading;
static Image* picture;
static Box* root;

static void record(Json row) {
    if (row.value("event", "") != "complete" && row.contains("pass") && !row["pass"].get<bool>()) ++failures;
    const auto text=row.dump();
    std::printf("JF_PROBE %s\n",text.c_str());std::fflush(stdout);
    if (results) { std::fprintf(results,"%s\n",text.c_str()); std::fflush(results); }
}
static void require(bool condition,const char* message) {
    if (!condition) throw std::runtime_error(message);
}
static void pump() { Application::requestRedraw(); require(Application::mainLoop(),"probe cancelled"); }

// Spatial color must vary on both axes; flat fields cannot detect collapsed UVs.
static void spatialPixelTests() {
    VideoDeko surface(*picture,64,64);
    for (int variant=0;variant<3;++variant) for (int format=0;format<4;++format) {
        const bool high=format==JF_YUV420P10 || format==JF_P010;
        const bool nv=format==JF_NV12 || format==JF_P010;
        const int unit=high?2:1, scale=high?4:1, stride=32;
        std::array<std::vector<unsigned char>,3> planes;
        for(auto& plane:planes)plane.resize(stride*8);
        const auto write=[&](int plane,int x,int y,int component,int components,int value) {
            unsigned code=value*scale;
            if(format==JF_P010)code<<=6;
            auto* dest=planes[plane].data()+y*stride+(x*components+component)*unit;
            dest[0]=code&255;if(high)dest[1]=code>>8;
        };
        for(int y=0;y<8;++y)for(int x=0;x<8;++x)write(0,x,y,0,1,128);
        for(int y=0;y<4;++y)for(int x=0;x<4;++x) {
            const int u=variant==2?70+35*x:((variant==1?y:x)<2?80:176);
            const int v=variant==2?85+25*y:((variant==1?x:y)<2?80:176);
            write(1,x,y,0,nv?2:1,u);
            write(nv?1:2,x,y,nv?1:0,nv?2:1,v);
        }
        JfVideoFrame frame{};frame.width=8;frame.height=8;frame.format=format;frame.matrix=709;
        frame.source[2]=8;frame.source[3]=8;frame.destination[2]=64;frame.destination[3]=64;
        if(variant==2) {
            frame.source[0]=frame.source[1]=1;frame.source[2]=frame.source[3]=7;
            frame.rotation=90;frame.chroma_x=-.5f;frame.chroma_y=.5f;
        }
        for(int p=0;p<3;++p){frame.planes[p]=planes[p].data();frame.strides[p]=stride;}
        auto& target=surface.target();
        require(target.begin(target.user,&frame)>=0 && target.end(target.user)>=0,"spatial render failed");
        const auto pixels=surface.readPixels();
        for(int y:{16,48})for(int x:{16,48}) {
            double u=(variant==1?y:x)<32?80.:176.,v=(variant==1?x:y)<32?80.:176.;
            if(variant==2) {
                // Independent pixel-center -> rotated crop -> bilinear source
                // texel calculation. Gradients expose siting/crop errors.
                const double rx=(y+.5)/64., ry=1-(x+.5)/64.;
                const double tx=std::clamp(((1+6*rx)/8.+.0625)*4-.5,0.,3.);
                const double ty=std::clamp(((1+6*ry)/8.-.0625)*4-.5,0.,3.);
                u=70+35*tx;v=85+25*ty;
            }
            const double yy=(128.-16)/219,cb=(u-128)/224,cr=(v-128)/224;
            const std::array<double,3> linear{yy+1.5748*cr,yy-.1873242729*cb-.4681242729*cr,yy+1.8556*cb};
            std::array<int,3> expected{},actual{};bool pass=true;
            for(int c=0;c<3;++c) {
                expected[c]=std::lround(255*std::clamp(linear[c],0.0,1.0));
                actual[c]=pixels[(y*64+x)*4+c];pass=pass && std::abs(actual[c]-expected[c])<=3;
            }
            record({{"event","spatial_pixel"},{"variant",variant},{"format",format},{"x",x},{"y",y},{"expected",expected},{"rgb",actual},{"pass",pass}});
        }
        pump();
    }
}

static void pixelTests() {
    VideoDeko surface(*picture,64,64);
    for (int format=0;format<4;++format) for (int matrix : {601,709,2020}) for (bool full : {false,true}) {
        // Padded lines intentionally exercise pitch handling independently of
        // the tightly packed GPU transfer. Compare to known primary colors.
        const bool high=format==JF_YUV420P10 || format==JF_P010;
        const bool nv=format==JF_NV12 || format==JF_P010;
        const int unit=high?2:1;
        const int stride=32;
        std::array<std::vector<unsigned char>,3> planes;
        for (auto& p:planes) p.resize(stride*4);
        const float kr=matrix==601?.299f:matrix==2020?.2627f:.2126f;
        const float kb=matrix==601?.114f:matrix==2020?.0593f:.0722f;
        const float max=high?1023.f:255.f;
        const float y=full?max*kr:(high?64.f:16.f)+(high?876.f:219.f)*kr;
        const float u=(high?512.f:128.f)-(full?max:(high?896.f:224.f))*kr/(2*(1-kb));
        const float v=(high?512.f:128.f)+(full?max:(high?896.f:224.f))/2;
        const auto fill=[&](int plane,int component,float value,int w,int h,int components) {
            auto code=static_cast<unsigned>(std::clamp(std::lround(value),0L,static_cast<long>(max)));
            if (format==JF_P010) code<<=6;
            for(int row=0;row<h;++row) for(int col=0;col<w;++col) {
                auto* dst=planes[plane].data()+row*stride+(col*components+component)*unit;
                dst[0]=code&255; if(high) dst[1]=code>>8;
            }
        };
        fill(0,0,y,4,4,1); fill(1,0,u,2,2,nv?2:1);
        fill(nv?1:2,nv?1:0,v,2,2,nv?2:1);
        JfVideoFrame frame{};
        frame.width=4;frame.height=4;frame.format=format;frame.matrix=matrix;frame.full_range=full;
        frame.source[2]=4;frame.source[3]=4;frame.destination[2]=64;frame.destination[3]=64;
        for(int i=0;i<3;++i) {frame.planes[i]=planes[i].data();frame.strides[i]=stride;}
        auto& target=surface.target();
        require(target.begin(target.user,&frame)>=0 && target.end(target.user)>=0,"pixel render failed");
        const auto pixels=surface.readPixels();
        const auto gpuY=surface.readUploadedPlane(0);
        const size_t offset=(32*64+32)*4;
        const std::array<int,3> actual{pixels[offset],pixels[offset+1],pixels[offset+2]};
        const bool pass=actual[0]>=251 && actual[1]<=4 && actual[2]<=4;
        record({{"event","pixel"},{"format",format},{"matrix",matrix},{"full",full},{"rgb",actual},
                {"uploaded_y_low",gpuY[0]},{"uploaded_y_high",high?gpuY[1]:0},{"pass",pass}});
        pump();
    }
    {
        std::array<unsigned char,32> y{};
        std::array<unsigned char,16> u{},v{};u.fill(128);v.fill(128);
        for(int row=0;row<4;++row) for(int col=0;col<4;++col) y[row*8+col]=row<2?16:235;
        JfVideoFrame frame{};
        frame.planes[0]=y.data()+24;frame.planes[1]=u.data();frame.planes[2]=v.data();
        frame.strides[0]=-8;frame.strides[1]=8;frame.strides[2]=8;
        frame.width=4;frame.height=4;frame.format=JF_YUV420P;frame.matrix=709;frame.rotation=90;
        frame.source[2]=4;frame.source[3]=4;frame.destination[2]=64;frame.destination[3]=64;
        auto& target=surface.target();
        require(target.begin(target.user,&frame)>=0 && target.end(target.user)>=0,"rotation render failed");
        const auto pixels=surface.readPixels();
        record({{"event","rotation_negative_pitch"},{"left",pixels[(32*64+8)*4]},
                {"right",pixels[(32*64+56)*4]},
                {"pass",pixels[(32*64+8)*4]<=2 && pixels[(32*64+56)*4]>=253}});
        pump();
    }
    // Both libass coverage and premultiplied bitmap subtitles must actually
    // change GPU pixels. Start with a cleared black video surface.
    for(bool bgra : {false,true}) {
        auto& target=surface.target(); require(target.begin(target.user,nullptr)>=0,"overlay clear failed");
        const std::array<unsigned char,16> bitmap=bgra?
            std::array<unsigned char,16>{0,0,128,128,0,0,128,128,0,0,128,128,0,0,128,128}:
            std::array<unsigned char,16>{128,128,128,128};
        JfSubtitle sub{bitmap.data(),bgra?8:2,2,2,0,0,64,64,bgra,0xff000000};
        require(target.subtitle(target.user,&sub)>=0 && target.end(target.user)>=0,"subtitle blend failed");
        const auto pixels=surface.readPixels(); const size_t offset=(32*64+32)*4;
        record({{"event","subtitle_pixel"},{"bgra",bgra},{"red",pixels[offset]},
                {"pass",std::abs(int(pixels[offset])-128)<=2 && pixels[offset+1]==0 && pixels[offset+2]==0}});
        pump();
    }
}

// Double precision reference operates on the quantized input signal, so the
// comparison measures shader math rather than ten-bit encoder rounding.
static std::array<int,3> hdrReference(std::array<double,3> rgb,int transfer,const float* gamut,double peak) {
    for (auto& value:rgb) {
        value=std::max(value,0.0);
        if (transfer==JF_TRANSFER_PQ) {
            const double p=std::pow(value,32.0/2523.0);
            value=10000.0*std::pow(std::max(p-3424.0/4096.0,0.0)/
                std::max(2413.0/128.0-2392.0/128.0*p,1e-9),16384.0/2610.0);
        } else {
            value=value<=0.5?value*value/3.0:
                (std::exp((value-0.55991073)/0.17883277)+0.28466892)/12.0;
        }
    }
    if (transfer==JF_TRANSFER_HLG) {
        const double sceneY=0.2627*rgb[0]+0.6780*rgb[1]+0.0593*rgb[2];
        for (auto& value:rgb) value*=1000.0*std::pow(std::max(sceneY,0.0),0.2);
    }
    std::array<double,3> linear{};
    for (int row=0;row<3;++row) for (int col=0;col<3;++col)
        linear[row]+=gamut[row*3+col]*rgb[col]/203.0;
    for (auto& value:linear) value=std::max(value,0.0);
    const double y=std::max(0.2126*linear[0]+0.7152*linear[1]+0.0722*linear[2],0.0);
    const double white=peak/203.0;
    const double mapped=y*(1.0+y/(white*white))/(1.0+y);
    std::array<int,3> result{};
    for (int component=0;component<3;++component) {
        const double value=std::max(linear[component]*(y>1e-9?mapped/y:0.0),0.0);
        const double encoded=value<0.018?4.5*value:1.099*std::pow(value,0.45)-0.099;
        result[component]=static_cast<int>(std::lround(255.0*std::clamp(encoded,0.0,1.0)));
    }
    return result;
}

static void hdrPixelTests() {
    heading->setText("HDR PQ/HLG GPU reference checks");
    VideoDeko surface(*picture,64,64);
    for (int transfer:{JF_TRANSFER_PQ,JF_TRANSFER_HLG}) for (int format:{JF_YUV420P10,JF_P010}) {
        int previous=-1;
        // PQ samples are specified in nits; HLG samples span its code domain.
        const std::array<double,8> ramp=transfer==JF_TRANSFER_PQ?
            std::array<double,8>{0,1,10,100,203,400,1000,10000}:
            std::array<double,8>{0,0.05,0.15,0.3,0.5,0.65,0.8,1};
        for (int sample=0;sample<9;++sample) {
            const bool gamutCase=sample==8;
            double signal=gamutCase?0.0:ramp[sample];
            if (transfer==JF_TRANSFER_PQ && !gamutCase) {
                const double power=std::pow(signal/10000.0,2610.0/16384.0);
                signal=std::pow((3424.0/4096.0+2413.0/128.0*power)/
                    (1.0+2392.0/128.0*power),2523.0/32.0);
            }
            const std::array<double,3> input=gamutCase?std::array<double,3>{0.7,0.3,0.2}:
                std::array<double,3>{signal,signal,signal};
            const double y=0.2627*input[0]+0.6780*input[1]+0.0593*input[2];
            const double cb=(input[2]-y)/(2.0*(1.0-0.0593));
            const double cr=(input[0]-y)/(2.0*(1.0-0.2627));
            const std::array<int,3> code{static_cast<int>(std::lround(64+876*y)),
                static_cast<int>(std::lround(512+896*cb)),static_cast<int>(std::lround(512+896*cr))};
            const bool nv=format==JF_P010;
            std::array<std::vector<unsigned char>,3> planes;
            for (auto& plane:planes) plane.resize(128);
            const auto fill=[&](int plane,int component,int value,int w,int h,int components) {
                unsigned raw=std::clamp(value,0,1023);if(nv)raw<<=6;
                for(int row=0;row<h;++row) for(int col=0;col<w;++col) {
                    auto* dst=planes[plane].data()+row*16+(col*components+component)*2;
                    dst[0]=raw&255;dst[1]=raw>>8;
                }
            };
            fill(0,0,code[0],4,4,1);fill(1,0,code[1],2,2,nv?2:1);
            fill(nv?1:2,nv?1:0,code[2],2,2,nv?2:1);
            JfVideoFrame frame{};
            frame.width=4;frame.height=4;frame.format=format;frame.matrix=2020;
            frame.transfer=transfer;frame.peak_nits=1000;
            frame.gamut[0]=frame.gamut[4]=frame.gamut[8]=1;
            if (gamutCase) {
                const std::array<float,9> conversion{1.660491f,-0.587641f,-0.072850f,
                    -0.124550f,1.132900f,-0.008349f,-0.018151f,-0.100579f,1.118730f};
                std::copy(conversion.begin(),conversion.end(),frame.gamut);
            }
            frame.source[2]=4;frame.source[3]=4;frame.destination[2]=64;frame.destination[3]=64;
            for(int i=0;i<3;++i) {frame.planes[i]=planes[i].data();frame.strides[i]=16;}
            const double qy=(code[0]-64)/876.0,qu=(code[1]-512)/896.0,qv=(code[2]-512)/896.0;
            const std::array<double,3> quantized{qy+2*(1-.2627)*qv,
                qy-2*.0593*(1-.0593)/.6780*qu-2*.2627*(1-.2627)/.6780*qv,
                qy+2*(1-.0593)*qu};
            const auto expected=hdrReference(quantized,transfer,frame.gamut,frame.peak_nits);
            auto& target=surface.target();
            require(target.begin(target.user,&frame)>=0 && target.end(target.user)>=0,"HDR pixel render failed");
            const auto pixels=surface.readPixels();const size_t offset=(32*64+32)*4;
            const std::array<int,3> actual{pixels[offset],pixels[offset+1],pixels[offset+2]};
            bool pass=true;
            for(int i=0;i<3;++i) pass=pass && std::abs(actual[i]-expected[i])<=3;
            if(!gamutCase) {pass=pass && actual[0]>=previous;previous=actual[0];}
            record({{"event","hdr_pixel"},{"transfer",transfer},{"format",format},{"sample",sample},
                {"gamut_case",gamutCase},{"rgb",actual},{"expected",expected},{"pass",pass}});
            pump();
        }
    }
}

static void playback(const char* clip,int width,int height,bool subtitles,bool hardware) {
    heading->setText(std::string("deko3d / ")+clip+(subtitles?" / controls + subtitles":""));
    VideoDeko surface(*picture,width,height);
    mpv_handle* mpv=mpv_create(); require(mpv,"mpv allocation failed");
    mpv_render_context* renderer=nullptr;
    try {
        for(const auto& pair:std::array<std::array<const char*,2>,12>{{
            {"config","no"},{"terminal","no"},{"vo","libmpv"},{"ao","sdl"},
            {"hwdec",hardware?"nvtegra":"no"},{"hwdec-codecs","h264,hevc"},
            {"audio-samplerate","48000"},{"audio-format","s16"},{"audio-channels","stereo"},
            {"sid","no"},{"autoload-files","no"},{"gapless-audio","yes"}}})
            require(mpv_set_option_string(mpv,pair[0],pair[1])>=0,"mpv option failed");
        mpv_request_log_messages(mpv,"v");
        require(mpv_initialize(mpv)>=0,"mpv initialization failed");
        mpv_render_param init[]={{MPV_RENDER_PARAM_API_TYPE,const_cast<char*>("deko3d")},{}};
        require(mpv_render_context_create(&renderer,mpv,init)>=0,"deko3d backend unavailable");
        const std::string file=std::string("romfs:/")+clip+".mp4";
        const char* load[]={"loadfile",file.c_str(),nullptr};
        require(mpv_command(mpv,load)>=0,"load failed");
        const auto began=Clock::now();
        int frames=0,errors=0,endReason=-1;
        long long totalUs=0,maxUs=0;
        int64_t drops=-1,decoderDrops=-1;
        double maxSync=0,firstMs=-1,pausedPosition=0;
        bool paused=false,resumed=false,seekForward=false,seekBack=false,subtitleHidden=false,subtitleRestored=false;
        bool pauseStable=false,seekForwardSeen=false,seekBackSeen=false,textSeen=false;
        std::string activeDecoder,audio,transfer;
        std::vector<unsigned char> subtitleOn;
        bool subtitlePixels=false;
        for (;;) {
            const double wall=std::chrono::duration<double>(Clock::now()-began).count();
            if(wall>35) {++errors;break;}
            const mpv_event* event;
            bool ended=false;
            while((event=mpv_wait_event(mpv,0))->event_id!=MPV_EVENT_NONE) {
                if(event->event_id==MPV_EVENT_LOG_MESSAGE && messages) {
                    auto* log=static_cast<mpv_event_log_message*>(event->data);
                    std::fprintf(messages,"[%s] %s: %s",log->level,log->prefix,log->text);
                }
                if(event->event_id==MPV_EVENT_FILE_LOADED && subtitles) {
                    const char* sub[]={"sub-add","romfs:/track.srt","select",nullptr};
                    if(mpv_command(mpv,sub)<0) ++errors;
                }
                if(event->event_id==MPV_EVENT_END_FILE) {
                    auto* end=static_cast<mpv_event_end_file*>(event->data);
                    endReason=end->reason;if(end->error<0) ++errors;ended=true;
                }
            }
            if(ended) break;
            double position=0;
            mpv_get_property(mpv,"time-pos",MPV_FORMAT_DOUBLE,&position);
            if(subtitles) {
                if(wall>=2 && !paused) {int flag=1;mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag);paused=true;pausedPosition=position;}
                if(wall>=2.5 && !subtitleHidden) {
                    pauseStable=std::abs(position-pausedPosition)<.15;
                    subtitleOn=surface.readPixels();
                    mpv_set_property_string(mpv,"sid","no");subtitleHidden=true;
                }
                if(wall>=3 && !subtitleRestored) {
                    auto off=surface.readPixels();size_t different=0;
                    for(size_t i=0;i<off.size();i+=4) if(off[i]!=subtitleOn[i] || off[i+1]!=subtitleOn[i+1] || off[i+2]!=subtitleOn[i+2]) ++different;
                    subtitlePixels=different>40;
                    mpv_set_property_string(mpv,"sid","auto");subtitleRestored=true;
                }
                if(wall>=3.5 && !resumed) {int flag=0;mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag);resumed=true;}
                if(wall>=4.5 && !seekForward) {const char* cmd[]={"seek","7","absolute+exact",nullptr};mpv_command(mpv,cmd);seekForward=true;}
                if(wall>=5.1 && wall<5.5 && position>=7) seekForwardSeen=true;
                if(wall>=5.5 && !seekBack) {const char* cmd[]={"seek","2","absolute+exact",nullptr};mpv_command(mpv,cmd);seekBack=true;}
                if(wall>=6 && wall<7 && position<4) seekBackSeen=true;
            }
            if(mpv_render_context_update(renderer)&MPV_RENDER_UPDATE_FRAME) {
                int dimensions[]={width,height};int wait=0;
                mpv_render_param params[]={{MPV_RENDER_PARAM_SW_SIZE,dimensions},
                    {static_cast<mpv_render_param_type>(JF_MPV_DEKO_TARGET),&surface.target()},
                    {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME,&wait},{}};
                const auto start=Clock::now();
                if(mpv_render_context_render(renderer,params)<0) {++errors;break;}
                auto us=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
                if(firstMs<0) firstMs=wall*1000;
                ++frames;totalUs+=us;maxUs=std::max(maxUs,static_cast<long long>(us));
            }
            const auto stringProperty=[&](const char* key,std::string& value) {
                if(char* text=mpv_get_property_string(mpv,key)) {if(*text)value=text;mpv_free(text);}
            };
            stringProperty("hwdec-current",activeDecoder);stringProperty("current-ao",audio);
            stringProperty("video-params/gamma",transfer);
            if(char* text=mpv_get_property_string(mpv,"sub-text")) {textSeen|=*text!=0;mpv_free(text);}
            mpv_get_property(mpv,"frame-drop-count",MPV_FORMAT_INT64,&drops);
            mpv_get_property(mpv,"decoder-frame-drop-count",MPV_FORMAT_INT64,&decoderDrops);
            double sync=0;if(mpv_get_property(mpv,"avsync",MPV_FORMAT_DOUBLE,&sync)>=0) maxSync=std::max(maxSync,std::abs(sync));
            pump();
        }
        const bool controls=!subtitles || (pauseStable && resumed && seekForwardSeen && seekBackSeen && subtitlePixels && textSeen);
        const std::string_view name(clip);
        const bool transferCorrect=(!name.starts_with("hevc10-pq-") || transfer=="pq") &&
            (!name.starts_with("hevc10-hlg-") || transfer=="hlg");
        const bool pass=transferCorrect && endReason==MPV_END_FILE_REASON_EOF && errors==0 && frames>=350 && drops<=5 && decoderDrops==0 &&
                        (!hardware || (activeDecoder=="nvtegra" && surface.sharedFrames()>=350)) && audio=="sdl" && controls &&
                        (subtitles || frames<=365) && maxSync<.1;
        record({{"event","playback"},{"clip",clip},{"width",width},{"height",height},{"subtitles",subtitles},
                {"hwdec",activeDecoder},{"audio",audio},{"transfer",transfer},{"frames",frames},{"drops",drops},{"decoder_drops",decoderDrops},
                {"render_mean_ms",frames?totalUs/1000./frames:0},{"render_max_ms",maxUs/1000.},{"first_ms",firstMs},
                {"avsync_max",maxSync},{"end_reason",endReason},{"errors",errors},{"pause_stable",pauseStable},
                {"seek_forward",seekForwardSeen},{"seek_backward",seekBackSeen},{"subtitle_pixels",subtitlePixels},
                {"subtitle_parts",surface.subtitleParts()},{"subtitle_text",textSeen},{"pass",pass}});
        record({{"event","shared_frames"},{"clip",clip},{"frames",surface.sharedFrames()},
                {"pass",hardware?surface.sharedFrames()>=350:surface.sharedFrames()==0}});
        const auto stats=surface.stats();
        record({{"event","render_stages"},{"clip",clip},{"hardware",hardware},
                {"frames",stats.frames},{"mapping_creates",stats.mappingCreates},{"mapping_hits",stats.mappingHits},
                {"reuse_wait_mean_us",stats.frames?stats.waitUs/double(stats.frames):0},
                {"import_mean_us",stats.frames?stats.importUs/double(stats.frames):0},
                {"submit_mean_us",stats.frames?stats.submitUs/double(stats.frames):0},
                {"pass",!hardware || (stats.mappingHits>300 && stats.mappingCreates<=32)}});
        if(messages) std::fflush(messages);
        mpv_render_context_free(renderer);renderer=nullptr;
        mpv_terminate_destroy(mpv);
    } catch (...) {
        if(renderer) mpv_render_context_free(renderer);
        mpv_terminate_destroy(mpv);throw;
    }
}

// Compare an identical paused decoded frame against the established copy-back
// path. This catches tiling, padding, plane offsets and 10-bit sampling errors
// that successful decoding and frame-rate counters cannot detect.
static std::vector<unsigned char> still(const char* clip,const char* decoder, double& position,
                                       unsigned long& shared) {
    VideoDeko surface(*picture,1280,720);
    mpv_handle* mpv=mpv_create(); require(mpv,"still allocation failed");
    mpv_render_context* renderer=nullptr;
    try {
        for(const auto& pair:std::array<std::array<const char*,2>,9>{{
            {"config","no"},{"terminal","no"},{"vo","libmpv"},{"ao","null"},
            {"hwdec",decoder},{"hwdec-codecs","h264,hevc"},{"pause","yes"},
            {"start","1"},{"sid","no"}}})
            require(mpv_set_option_string(mpv,pair[0],pair[1])>=0,"still option failed");
        require(mpv_initialize(mpv)>=0,"still init failed");
        mpv_render_param init[]={{MPV_RENDER_PARAM_API_TYPE,const_cast<char*>("deko3d")},{}};
        require(mpv_render_context_create(&renderer,mpv,init)>=0,"still renderer failed");
        const std::string file=std::string("romfs:/")+clip+".mp4";
        const char* load[]={"loadfile",file.c_str(),nullptr};require(mpv_command(mpv,load)>=0,"still load failed");
        const auto began=Clock::now();
        bool rendered=false;
        while(std::chrono::duration<double>(Clock::now()-began).count()<2) {
            while(mpv_wait_event(mpv,0)->event_id!=MPV_EVENT_NONE) {}
            if(mpv_render_context_update(renderer)&MPV_RENDER_UPDATE_FRAME) {
                int dimensions[]={1280,720};int wait=0;
                mpv_render_param params[]={{MPV_RENDER_PARAM_SW_SIZE,dimensions},
                    {static_cast<mpv_render_param_type>(JF_MPV_DEKO_TARGET),&surface.target()},
                    {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME,&wait},{}};
                require(mpv_render_context_render(renderer,params)>=0,"still render failed");rendered=true;
            }
            pump();
        }
        require(rendered && mpv_get_property(mpv,"time-pos",MPV_FORMAT_DOUBLE,&position)>=0,"still missing frame");
        char* active=mpv_get_property_string(mpv,"hwdec-current");
        const bool correct=active && std::string(active)==decoder;mpv_free(active);
        require(correct,"still decoder fallback");
        auto pixels=surface.readPixels();shared=surface.sharedFrames();
        mpv_render_context_free(renderer);renderer=nullptr;mpv_terminate_destroy(mpv);
        return pixels;
    } catch(...) {
        if(renderer) mpv_render_context_free(renderer);
        mpv_terminate_destroy(mpv);throw;
    }
}

static void sharedPixelTests() {
    for(const char* clip:{"h264-720p-4m","h264-1080p-4m","hevc-1080p-4m","hevc10-1080p-4m"}) {
        heading->setText(std::string("Zero-copy pixel comparison / ")+clip);
        double referencePosition=0,position=0;unsigned long referenceShared=0,shared=0;
        auto reference=still(clip,"nvtegra-copy",referencePosition,referenceShared);
        auto actual=still(clip,"nvtegra",position,shared);
        uint64_t total=0;int maximum=0,low=255,high=0;
        for(size_t i=0;i<actual.size();++i) if(i%4!=3) {
            int difference=std::abs(int(reference[i])-int(actual[i]));
            total+=difference;maximum=std::max(maximum,difference);
            low=std::min(low,int(actual[i]));high=std::max(high,int(actual[i]));
        }
        const double mean=total/(1280.*720*3);
        record({{"event","shared_pixel_comparison"},{"clip",clip},{"reference_position",referencePosition},
            {"position",position},{"mean_error",mean},{"max_error",maximum},{"shared_frames",shared},
            {"pass",std::abs(position-referencePosition)<.001 && mean<1 && maximum<=8 && high-low>100 &&
                     shared>0 && referenceShared==0}});
    }
}

static void offlinePlayerTests() {
    const auto name = "Feature probe " + std::to_string(getCPUTimeUsec()) + " [00000000000000000000000000000001].mp4";
    const auto path = std::string("sdmc:/switch/jellyfin_nx/downloads/") + name;
    std::filesystem::create_directories("sdmc:/switch/jellyfin_nx/downloads");
    { std::ifstream input("romfs:/h264-720p-4m.mp4",std::ios::binary);
      std::ofstream output(path,std::ios::binary|std::ios::trunc);
      require(input.good() && output.good(),"offline fixture open failed");
      output << input.rdbuf(); output.flush(); require(output.good(),"offline fixture copy failed"); }
    VideoPlayer* player = nullptr;
    try {
        picture->setVisibility(Visibility::GONE);
        jellyfin::Session identity{"https://offline.invalid","probe","local",""};
        jellyfin::Item item; item.id="00000000000000000000000000000001";item.name="Feature probe";item.runtimeSeconds=12;
        ClientState::registerDownload(identity,item,path);
        const auto textures = static_cast<DKNVGcontext*>(nvgInternalParams(Application::getNVGContext())->userPtr)->renderer->RegisteredTextureCount();
        for (int cycle=0;cycle<2;++cycle) {
            const double resume = ClientState::offline(name).value("position",0.0);
            player=new VideoPlayer(path,"","Offline production player","","off",resume,12,{},false,false,true);
            player->setGrow(1); root->addView(player);
            auto wait = [&](auto predicate) {
                const auto begin=Clock::now();
                do { player->tick();pump();require(!player->isFailed(),"offline player failed");if(predicate())return; }
                while (Clock::now()-begin<std::chrono::seconds(20));
                throw std::runtime_error("offline player timed out");
            };
            wait([&]{return player->isPlaying() && player->position()>resume+.25;});
            require(player->seekTo(4),"offline native seek failed");
            wait([&]{return player->position()>4.2;});
            player->setPaused(true);wait([&]{return player->isPaused();});
            player->setSubtitleDelay(.5);
            require(player->setExternalSubtitle("1\n00:00:01,000 --> 00:00:10,000\nOffline subtitle probe\n"),"offline subtitle failed");
            player->setSubtitleDelay(-.25);
            ClientState::setDelay(identity,item.id,-.25);
            require(ClientState::delay(identity,item.id)==-.25,"subtitle delay persistence failed");
            player->setPaused(false);wait([&]{return !player->isPaused();});
            require(player->clearExternalSubtitle(),"offline subtitle clear failed");
            require(player->reload(path,"",2,true,true),"offline reload failed");
            wait([&]{return player->isPlaying() && player->isPaused();});
            ClientState::setPosition(name,2,false);
            record({{"event","offline_playback"},{"cycle",cycle},{"resume",resume},{"seek",true},{"reload",true},{"subtitles",true},{"pass",true}});
            player->stop(); root->removeView(player); player=nullptr;
            for(int i=0;i<8;++i)pump();
            require(static_cast<DKNVGcontext*>(nvgInternalParams(Application::getNVGContext())->userPtr)->renderer->RegisteredTextureCount()==textures,"offline texture retention");
        }
        ClientState::eraseDownload(name);std::remove(path.c_str());picture->setVisibility(Visibility::VISIBLE);
    } catch (...) {
        if(player){player->stop();root->removeView(player);}
        std::remove(path.c_str());picture->setVisibility(Visibility::VISIBLE);throw;
    }
}

int main(int argc,char** argv) {
    const bool chromaOnly=argc>0 && std::string_view(argv[0]).find("chroma_probe")!=std::string_view::npos;
#ifndef DEBUG
    const int logging=__nxlink_host.s_addr?nxlinkStdio():-1;
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);
    diagnostics::start("sdmc:/switch/jellyfin_nx");
    if(!Application::init()) return 1;
    Application::createWindow("Jellyfin NX deko3d probe");Application::setGlobalQuit(true);
    root=new Box(Axis::COLUMN);root->setBackgroundColor(nvgRGB(0,0,0));
    picture=new Image();picture->setGrow(1);picture->setWidthPercentage(100);root->addView(picture);
    heading=new Label();heading->setFontSize(22);heading->setText("GPU color correctness checks");root->addView(heading);
    Application::pushActivity(new Activity(root));
    results=std::fopen(chromaOnly?"sdmc:/switch/jellyfin_nx/chroma-test-results.jsonl":"sdmc:/switch/jellyfin_nx/deko-test-results.jsonl","w");
    messages=std::fopen(chromaOnly?"sdmc:/switch/jellyfin_nx/chroma-test-mpv.log":"sdmc:/switch/jellyfin_nx/deko-test-mpv.log","w");
    try {
        require(results,"cannot write probe results");
        record({{"event","start"},{"applet_type",appletGetAppletType()}});
        pump();spatialPixelTests();
        if(!chromaOnly) {
        pixelTests();hdrPixelTests();sharedPixelTests();offlinePlayerTests();
        for(const char* clip:{"h264-720p-4m","h264-1080p-4m","h264-1080p-8m","hevc-1080p-4m","hevc10-1080p-4m"})
            playback(clip,1280,720,false,true);
        playback("hevc10-pq-1080p-4m",1280,720,true,true);
        playback("hevc10-hlg-1080p-4m",1280,720,true,true);
        playback("h264-1080p-4m",1920,1080,false,true);
        playback("h264-1080p-4m",1280,720,true,true);
        playback("h264-1080p-4m",1280,720,false,false);
        }
    } catch(const std::exception& error) {record({{"event","error"},{"message",error.what()},{"pass",false}});}
    record({{"event","complete"},{"failed",failures},{"pass",failures==0}});
    if(results) std::fclose(results);if(messages) std::fclose(messages);
    heading->setText("Complete: "+std::to_string(failures)+" failures. Press +, then open FTP.");
    while(Application::mainLoop()) {}
    curl_global_cleanup();
#ifndef DEBUG
    if(logging>=0)close(logging);
#endif
    return failures?1:0;
}
