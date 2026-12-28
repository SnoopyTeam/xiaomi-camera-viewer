#pragma once
#include <windows.h>
#include <mmsystem.h>
#include <array>
#include <string>
#include <cstdint>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/base64.h>
#include <libavutil/opt.h>
}
#pragma comment(lib,"winmm.lib")

namespace xv::voice {
struct Encoder {
    AVCodecContext* ctx=nullptr;
    AVFrame* frame=nullptr;
    AVPacket* packet=nullptr;
    int rate=0, samples=0, wire=0;
    Encoder()=default;
    Encoder(const Encoder&)=delete;
    ~Encoder() {
        // Discard any delayed encoder output locally after release.
        if(ctx && packet && avcodec_is_open(ctx) && avcodec_send_frame(ctx,nullptr)>=0) {
            while(avcodec_receive_packet(ctx,packet)>=0) av_packet_unref(packet);
        }
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&ctx);
    }
    bool open(int codec,int declared,int durationMs=20) {
        const char* name=nullptr;
        switch(codec) {
        case 3: name="pcm_alaw"; wire=1027; break;
        case 4: name="libopus"; wire=1032; break;
        case 5: name="pcm_s16le"; wire=1024; break;
        case 6: name="pcm_mulaw"; wire=1026; break;
        default: return false;
        }
        rate=codec==4 ? 16000 : (declared==16000 ? 16000 : 8000);
        if(durationMs!=20 && !(codec==4 && durationMs==40)) return false;
        samples=rate*durationMs/1000;
        const AVCodec* enc=avcodec_find_encoder_by_name(name);
        if(!enc || !(ctx=avcodec_alloc_context3(enc))) return false;
        ctx->sample_rate=rate;
        ctx->sample_fmt=AV_SAMPLE_FMT_S16;
        ctx->time_base={1,rate};
        av_channel_layout_default(&ctx->ch_layout,1);
        if(codec==4) {
            ctx->bit_rate=24000;
            if(durationMs==40 && av_opt_set(ctx->priv_data,"frame_duration","40",0)<0) return false;
        }
        if(avcodec_open2(ctx,enc,nullptr)<0 || (ctx->frame_size && ctx->frame_size!=samples)) return false;
        frame=av_frame_alloc();
        packet=av_packet_alloc();
        if(!frame || !packet) return false;
        frame->nb_samples=samples;
        frame->format=ctx->sample_fmt;
        frame->sample_rate=rate;
        frame->pts=0;
        av_channel_layout_default(&frame->ch_layout,1);
        return av_frame_get_buffer(frame,0)>=0;
    }
    std::string encode(const void* data) {
        if(av_frame_make_writable(frame)<0) return {};
        memcpy(frame->data[0],data,samples*2);
        av_packet_unref(packet);
        if(avcodec_send_frame(ctx,frame)<0 || avcodec_receive_packet(ctx,packet)<0) return {};
        frame->pts+=samples;
        char text[1650];
        if(packet->size<=0 || packet->size>1200 ||
           !av_base64_encode(text,sizeof(text),packet->data,packet->size)) return {};
        return text;
    }
};

struct Mic {
    HWAVEIN device=nullptr;
    WAVEHDR buffers[4]{};
    int16_t pcm[4][640]{};
    Mic()=default;
    Mic(const Mic&)=delete;
    ~Mic() { close(); }
    void close() {
        if(!device) return;
        waveInReset(device);
        for(auto& h:buffers) if(h.dwFlags&WHDR_PREPARED) waveInUnprepareHeader(device,&h,sizeof(h));
        waveInClose(device);
        device=nullptr;
    }
    bool open(int rate,int samples=0) {
        if(samples==0) samples=rate/50;
        if(samples<=0 || samples>640 || (rate!=8000 && rate!=16000)) return false;
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM,1,DWORD(rate),DWORD(rate*2),2,16,0};
        if(waveInOpen(&device,WAVE_MAPPER,&fmt,0,0,CALLBACK_NULL)!=MMSYSERR_NOERROR) return false;
        for(int i=0;i<4;i++) {
            auto& h=buffers[i];
            h.lpData=reinterpret_cast<char*>(pcm[i]);
            h.dwBufferLength=samples*2;
            if(waveInPrepareHeader(device,&h,sizeof(h)) || waveInAddBuffer(device,&h,sizeof(h))) return false;
        }
        return true;
    }
};
inline bool pressed() {
    DWORD pid=0;
    HWND w=GetForegroundWindow();
    if(!w || IsIconic(w)) return false;
    GetWindowThreadProcessId(w,&pid);
    return pid==GetCurrentProcessId() &&
        (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON)?VK_RBUTTON:VK_LBUTTON)&0x8000);
}
}
