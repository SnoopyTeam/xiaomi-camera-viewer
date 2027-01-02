#include "EnableAssertions.h"
#include "media/MotionPolicy.h"
#include "media/MotionSampler.h"
#include <cassert>
#include <iostream>
#include <thread>
#include <chrono>
#include <vector>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}
using namespace xv;
using namespace xv::motion;
static Image block(int left,int top,int value=220){
    Image image;image.fill(80);
    for(int y=top;y<top+25;++y)for(int x=left;x<left+35;++x)image[size_t(y)*width+x]=uint8_t(value);
    return image;
}
static void policy(){
    static_assert(cell(0,0)==0&&cell(159,89)==39);
    static_assert(settings(false,50,allZones)==0);
    Detector d;
    Image flat;flat.fill(80);
    assert(!d.sample(flat,50,allZones).hit);
    assert(!d.sample(flat,50,allZones).hit);
    auto a=block(20,25),b=block(65,25);
    assert(!d.sample(a,50,allZones).hit); // first transition
    assert(d.sample(b,50,allZones).hit);
    assert(!d.sample(b,50,allZones).hit);
    d.reset();assert(!d.sample(flat,100,allZones).hit);
    Image brighter; brighter.fill(150);
    assert(!d.sample(brighter,100,allZones).hit);
    Image dimmer;dimmer.fill(40);
    assert(!d.sample(dimmer,100,allZones).hit); // lighting changes do not trigger
    d.reset();const auto corner=uint64_t{1}<<0;
    assert(!d.sample(flat,100,corner).hit);
    assert(!d.sample(a,100,corner).hit);
    assert(!d.sample(b,100,corner).hit);
    assert(!d.sample(flat,100,0).hit);
    d.reset();auto x=flat;x[0]=255;assert(!d.sample(flat,100,allZones).hit);
    assert(!d.sample(x,100,allZones).hit);assert(!d.sample(flat,100,allZones).hit);
    EventLatch latch;
    assert(latch.update(1000,1000,5000));
    assert(!latch.update(2000,2000,5000)&&latch.active);
    assert(!latch.update(2000,6999,5000)&&latch.active);
    assert(!latch.update(2000,7000,5000)&&!latch.active);
    assert(!latch.update(3000,7500,5000));
    assert(latch.update(7500,7500,5000));
    std::cout<<"Motion, noise, brightness, zone and event timing tests passed.\n";
}
static void gpuTest(){
    HWND window=CreateWindowExW(0,L"STATIC",L"Synthetic Motion Test",WS_OVERLAPPEDWINDOW,
        0,0,350,240,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    if(!window){std::cout<<"GPU test unavailable: window\n";return;}
    D3D11Context gpu;std::string error;
    if(!gpu.initialize(window,error)){std::cout<<"GPU test unavailable: "<<error<<"\n";DestroyWindow(window);return;}
    // NV12 surfaces containing only synthetic grey and moving bright blocks.
    constexpr int sw=320,sh=180;
    auto create=[&](int left)->ComPtr<ID3D11Texture2D>{
        std::vector<uint8_t> data(sw*sh*3/2,128);
        std::fill_n(data.begin(),sw*sh,uint8_t(75));
        if(left>=0)for(int y=40;y<110;++y)for(int x=left;x<left+80;++x)data[y*sw+x]=220;
        D3D11_TEXTURE2D_DESC t{};
        t.Width=sw;t.Height=sh;t.MipLevels=1;t.ArraySize=1;t.Format=DXGI_FORMAT_NV12;
        t.SampleDesc.Count=1;t.Usage=D3D11_USAGE_DEFAULT;t.BindFlags=D3D11_BIND_DECODER;
        D3D11_SUBRESOURCE_DATA init{data.data(),sw,UINT(data.size())};
        ComPtr<ID3D11Texture2D> texture;
        gpu.device()->CreateTexture2D(&t,&init,texture.GetAddressOf());
        return texture;
    };
    auto flat=create(-1),a=create(20),b=create(180);
    if(!flat||!a||!b){std::cout<<"GPU test unavailable: synthetic NV12 textures\n";gpu.shutdown();DestroyWindow(window);return;}
    Sampler sampler;sampler.configure(true,80,allZones);
    AVFrame frame{};frame.format=AV_PIX_FMT_D3D11;frame.width=sw;frame.height=sh;
    auto sample=[&](ID3D11Texture2D* texture){
        frame.data[0]=reinterpret_cast<uint8_t*>(texture);frame.data[1]=nullptr;
        sampler.sample(gpu,&frame);
        // Ensure this synthetic GPU copy has actually executed before the next
        // sample; production intentionally never waits on the reader thread.
        D3D11_QUERY_DESC queryDesc{D3D11_QUERY_EVENT,0};
        ComPtr<ID3D11Query> query;
        if(SUCCEEDED(gpu.device()->CreateQuery(&queryDesc,query.GetAddressOf()))){
            gpu.context()->End(query.Get());gpu.context()->Flush();
            for(int i=0;i<1000&&gpu.context()->GetData(query.Get(),nullptr,0,0)==S_FALSE;++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }else gpu.context()->Flush();
        {const auto o=sampler.observation();std::cerr<<"sample state "<<o.state<<" score "<<o.score<<" hit "<<(o.hit!=0)<<std::endl;}
        std::this_thread::sleep_for(std::chrono::milliseconds(550));
    };
    sample(flat.Get());sample(flat.Get());
    for(int i=0;i<12&&!sampler.observation().hit;++i)sample((i%2)?b.Get():a.Get());
    auto observation=sampler.observation();
    std::cerr<<"GPU sampling state="<<observation.state<<" change="<<observation.score<<" motion="<<(observation.hit!=0)<<"\n";
    assert(observation.state==2 && observation.hit!=0);
    sampler.suppressPtz();sample(a.Get());assert(sampler.observation().hit==0);
    sampler.configure(false,80,allZones);sample(flat.Get());assert(sampler.observation().state==0);
    sampler.reset();flat.Reset();a.Reset();b.Reset();gpu.shutdown();DestroyWindow(window);
    std::cout<<"Synthetic GPU NV12 sampler and PTZ suppression passed.\n";
}
int main(){policy();gpuTest();}
