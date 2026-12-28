#include "render/VideoFrameTexture.h"
#include "render/TileFootprint.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>
extern "C" {
#include <libavutil/frame.h>
}
using namespace xv;
int main(){
    auto w=CreateWindowW(L"STATIC",L"bench",WS_POPUP,0,0,640,360,nullptr,nullptr,nullptr,nullptr);
    D3D11Context gpu; std::string err;
    if(!gpu.initialize(w,err)){puts(err.c_str());return 2;}
    VideoFrameTexture outputs[6];
    ComPtr<ID3D11Texture2D> input[6];
    AVFrame frames[6]{};
    for(int i=0;i<6;i++) {
        auto& f=frames[i]; f.width=i==2?2560:2304; f.height=i==2?1440:1296;
        f.format=AV_PIX_FMT_D3D11;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width=f.width;desc.Height=i==2?1536:1408;
        desc.Format=DXGI_FORMAT_NV12;desc.SampleDesc.Count=1;desc.ArraySize=desc.MipLevels=1;
        desc.BindFlags=0;
        std::vector<unsigned char> data(desc.Width*desc.Height*3/2,128);
        for(unsigned j=0;j<desc.Width*desc.Height;j++) data[j]=16+((j*37+i*29)%219);
        D3D11_SUBRESOURCE_DATA d{data.data(),desc.Width,0};
        auto hr=gpu.device()->CreateTexture2D(&desc,nullptr,&input[i]); if (FAILED(hr)){printf("error=%lx",hr);return 3;} gpu.context()->UpdateSubresource(input[i].Get(),0,nullptr,data.data(),desc.Width,0);
        f.data[0]=reinterpret_cast<unsigned char*>(input[i].Get());
    }
    ComPtr<ID3D11Query> event;
    D3D11_QUERY_DESC query{D3D11_QUERY_EVENT,0};
    assert(SUCCEEDED(gpu.device()->CreateQuery(&query,&event)));
    auto render=[&]{
        for(int i=0;i<6;++i) {
            TileFootprint scope(i==3||i==4?626.f:609.f,434.f);
            assert(outputs[i].update(gpu,&frames[i]));
        }
    };
    auto sync=[&]{
        gpu.context()->End(event.Get());gpu.context()->Flush();
        while(gpu.context()->GetData(event.Get(),nullptr,0,0)==S_FALSE) SwitchToThread();
    };
    for(int i=0;i<4;i++)render();
    sync();
    for(int r=0;r<3;r++) {
        auto start=std::chrono::steady_clock::now();
        for(int i=0;i<18;i++) render();
        sync();
        printf("%.3f ms/six ",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()/18);
    }
    unsigned long long fingerprint=0,bytes=0;
    for(int i=0;i<6;i++){
        ComPtr<ID3D11Resource> res; outputs[i].view()->GetResource(&res);
        ComPtr<ID3D11Texture2D> tex; res.As(&tex);
        D3D11_TEXTURE2D_DESC d{};tex->GetDesc(&d);
        printf("%u ",d.MipLevels);
        const auto n=d.MipLevels;
        d.MipLevels=1; d.Usage=D3D11_USAGE_STAGING; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        d.BindFlags=d.MiscFlags=0;
        for(unsigned k=0;k<n;k++){
            bytes+=4ull*d.Width*d.Height;
            if(k<4) {
                ComPtr<ID3D11Texture2D> copy;
                assert(SUCCEEDED(gpu.device()->CreateTexture2D(&d,nullptr,&copy)));
                gpu.context()->CopySubresourceRegion(copy.Get(),0,0,0,0,tex.Get(),k,nullptr);
                D3D11_MAPPED_SUBRESOURCE m{};
                assert(SUCCEEDED(gpu.context()->Map(copy.Get(),0,D3D11_MAP_READ,0,&m)));
                for(unsigned y=0;y<d.Height;y++){
                    auto* row=(unsigned*)((unsigned char*)m.pData+y*m.RowPitch);
                    for(unsigned x=0;x<d.Width;x++) fingerprint=fingerprint*31+row[x];
                }
                gpu.context()->Unmap(copy.Get(),0);
            }
            d.Width=std::max(1u,d.Width/2);d.Height=std::max(1u,d.Height/2);
        }
    }
    printf("bytes=%llu fingerprint=%llx\n",bytes,fingerprint);
}

