#include "media/MotionSampler.h"
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace xv::motion {
void Sampler::clearGpu(){
    pending_=false; outputView_.Reset();output_.Reset();staging_.Reset();
    processor_.Reset();enumerator_.Reset();sourceWidth_=sourceHeight_=0;
    format_=DXGI_FORMAT_UNKNOWN;
}
void Sampler::reset(){
    clearGpu();detector_.reset();next_=0;applied_=0;hit_=0;sample_=0;score_=0;state_=0;
}
bool Sampler::ensure(D3D11Context& gpu,const AVFrame* f,DXGI_FORMAT format){
    if(processor_&&staging_&&outputView_&&sourceWidth_==f->width&&sourceHeight_==f->height&&format_==format)return true;
    clearGpu();detector_.reset();hit_=0;sample_=0;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC d{};
    d.InputFrameFormat=D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    d.InputWidth=f->width;d.InputHeight=f->height;d.OutputWidth=width;d.OutputHeight=height;
    d.Usage=D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if(FAILED(gpu.videoDevice()->CreateVideoProcessorEnumerator(&d,enumerator_.GetAddressOf()))||
       FAILED(gpu.videoDevice()->CreateVideoProcessor(enumerator_.Get(),0,processor_.GetAddressOf())))return false;
    D3D11_TEXTURE2D_DESC t{};
    t.Width=width;t.Height=height;t.MipLevels=1;t.ArraySize=1;t.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    t.SampleDesc.Count=1;t.Usage=D3D11_USAGE_DEFAULT;t.BindFlags=D3D11_BIND_RENDER_TARGET;
    if(FAILED(gpu.device()->CreateTexture2D(&t,nullptr,output_.GetAddressOf())))return false;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};out.ViewDimension=D3D11_VPOV_DIMENSION_TEXTURE2D;
    if(FAILED(gpu.videoDevice()->CreateVideoProcessorOutputView(output_.Get(),enumerator_.Get(),&out,outputView_.GetAddressOf())))return false;
    t.Usage=D3D11_USAGE_STAGING;t.BindFlags=0;t.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    if(FAILED(gpu.device()->CreateTexture2D(&t,nullptr,staging_.GetAddressOf())))return false;
    auto* video=gpu.videoContext();
    const RECT src{0,0,f->width,f->height},dst{0,0,width,height};
    video->VideoProcessorSetStreamSourceRect(processor_.Get(),0,TRUE,&src);
    video->VideoProcessorSetStreamDestRect(processor_.Get(),0,TRUE,&dst);
    video->VideoProcessorSetOutputTargetRect(processor_.Get(),TRUE,&dst);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
    color.YCbCr_Matrix=1;color.Nominal_Range=f->color_range==AVCOL_RANGE_JPEG?
        D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255:D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    video->VideoProcessorSetStreamColorSpace(processor_.Get(),0,&color);
    video->VideoProcessorSetOutputColorSpace(processor_.Get(),&color);
    sourceWidth_=f->width;sourceHeight_=f->height;format_=format;
    return true;
}
void Sampler::sample(D3D11Context& gpu,const AVFrame* f){
    const auto request=requested_.load(std::memory_order_acquire);
    if(request!=applied_){reset();applied_=request;state_=request?1:0;}
    if(!request || !(request&allZones))return;
    const auto now=GetTickCount64();
    if(now<blockedUntil_.load()){
        detector_.reset();pending_=false;hit_=0;sample_=0;score_=0;state_=1;
        return;
    }
    if(now<next_)return;
    next_=now+500;
    if(!f || f->format!=AV_PIX_FMT_D3D11 || f->width<=0 || f->height<=0 || !f->data[0] || !gpu.valid()){
        state_=3;next_=now+5000;return;
    }
    auto* source=reinterpret_cast<ID3D11Texture2D*>(f->data[0]);
    D3D11_TEXTURE2D_DESC desc{};source->GetDesc(&desc);
    // GPU downscales to 160x90; transfer only one tiny BGRA surface. Never
    // stall the decoder for an unfinished copy: retry on the next sample.
    D3D11Context::ContextLock lock(gpu);
    if(!ensure(gpu,f,desc.Format)){clearGpu();state_=3;next_=now+5000;return;}
    if(pending_){
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr=gpu.context()->Map(staging_.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&mapped);
        if(hr==DXGI_ERROR_WAS_STILL_DRAWING){next_=now+100;return;}
        if(FAILED(hr)){clearGpu();detector_.reset();state_=3;next_=now+5000;return;}
        for(int y=0;y<height;++y){
            auto* p=static_cast<const uint8_t*>(mapped.pData)+size_t(y)*mapped.RowPitch;
            for(int x=0;x<width;++x,p+=4)
                image_[size_t(y)*width+x]=uint8_t((29*p[0]+150*p[1]+77*p[2])>>8);
        }
        gpu.context()->Unmap(staging_.Get(),0);pending_=false;
        auto reading=detector_.sample(image_,int(request>>40),request&allZones);
        score_=reading.permille;sample_=now;state_=2;
        if(reading.hit)hit_=now;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input{};
    input.ViewDimension=D3D11_VPIV_DIMENSION_TEXTURE2D;
    input.Texture2D.ArraySlice=UINT(reinterpret_cast<intptr_t>(f->data[1]));
    ComPtr<ID3D11VideoProcessorInputView> view;
    if(FAILED(gpu.videoDevice()->CreateVideoProcessorInputView(source,enumerator_.Get(),&input,view.GetAddressOf()))){
        state_=3;next_=now+5000;return;
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};stream.Enable=TRUE;stream.pInputSurface=view.Get();
    if(FAILED(gpu.videoContext()->VideoProcessorBlt(processor_.Get(),outputView_.Get(),0,1,&stream))){
        state_=3;next_=now+5000;return;
    }
    gpu.context()->CopyResource(staging_.Get(),output_.Get());pending_=true;
}
}
