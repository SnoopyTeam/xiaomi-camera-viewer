#include "app/ProcessMetrics.h"
#include <cassert>
#include <cstdio>
int main() {
    using namespace xv::metrics;
    assert(cpuPercent(10000000,1000,4)==25.0);
    assert(cpuPercent(40000000,1000,4)==100.0);
    assert(cpuPercent(0,1000,4)==0.0);
    assert(cpuPercent(0,0,4)<0);
    assert(ownEngine(L"pid_123_luid_0x0_phys_0_eng_0_engtype_3D",L"pid_123_"));
    assert(!ownEngine(L"pid_1234_luid_0x0_phys_0_eng_0_engtype_3D",L"pid_123_"));
    assert(busiest(busiest(-1,23),12)==23);
    assert(busiest(23,105)==100 && busiest(-1,-5)==-1);
    HWND window=CreateWindowW(L"STATIC",L"metrics test",WS_POPUP,0,0,640,360,nullptr,nullptr,nullptr,nullptr);
    xv::D3D11Context gpu;
    std::string error;
    if(!window || !gpu.initialize(window,error)) { printf("GPU init unavailable: %s\n",error.c_str()); return 2; }
    Sampler s; s.start(&gpu);
    const auto until=GetTickCount64()+2700;
    const float color[4]={0.1f,0.2f,0.3f,1.f};
    while(GetTickCount64()<until) {
        gpu.beginFrame(color);
        gpu.context()->Flush();
        Sleep(15);
    }
    const auto sample=s.snapshot();
    s.stop();
    gpu.shutdown();
    DestroyWindow(window);
    assert(sample.cpu>=0 && sample.cpu<=100 && sample.ram>0);
    assert(sample.gpu>=-1 && sample.gpu<=100);
    printf("CPU %.1f%%, RAM %.1f MiB, GPU %.1f%% (-1 if unavailable)\n",sample.cpu,sample.ram,sample.gpu);
    printf("Process metrics PASS\n");
}
