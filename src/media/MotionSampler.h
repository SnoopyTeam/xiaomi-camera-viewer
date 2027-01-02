#pragma once
#include "media/MotionPolicy.h"
#include "render/D3D11Context.h"
#include <atomic>

struct AVFrame;
namespace xv::motion {
// Only the reader thread touches D3D resources and detector history.
// Settings and observations cross the UI/reader boundary atomically.
struct Observation { uint64_t hit=0,sample=0;int score=0,state=0; };
class Sampler {
public:
    void configure(bool enabled,int sensitivity,uint64_t zones) {
        requested_.store(settings(enabled,sensitivity,zones),std::memory_order_release);
    }
    void suppressPtz(){blockedUntil_.store(GetTickCount64()+3000);}
    void reset();
    void sample(D3D11Context& gpu,const AVFrame* frame);
    Observation observation() const { return {hit_.load(),sample_.load(),score_.load(),state_.load()}; }
private:
    bool ensure(D3D11Context& gpu,const AVFrame* frame,DXGI_FORMAT format);
    void clearGpu();
    Detector detector_;
    Image image_{};
    std::atomic<uint64_t> requested_{0},blockedUntil_{0},hit_{0},sample_{0};
    std::atomic<int> score_{0},state_{0}; // 0 off, 1 warming up, 2 ready, 3 unsupported/failed
    uint64_t applied_=0,next_=0;
    bool pending_=false;
    int sourceWidth_=0,sourceHeight_=0;
    DXGI_FORMAT format_=DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    ComPtr<ID3D11VideoProcessorOutputView> outputView_;
    ComPtr<ID3D11Texture2D> output_,staging_;
};
}
