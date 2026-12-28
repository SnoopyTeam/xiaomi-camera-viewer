#pragma once
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <dxgi1_4.h>
#include "render/D3D11Context.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#pragma comment(lib,"pdh.lib")
#pragma comment(lib,"psapi.lib")

namespace xv {
namespace metrics {
inline double cpuPercent(uint64_t deltaTicks, uint64_t deltaMs, unsigned processors) {
    if (!deltaMs || !processors) return -1;
    return std::clamp(double(deltaTicks)/(100.0*double(deltaMs)*processors),0.0,100.0);
}
inline bool ownEngine(std::wstring_view instance, std::wstring_view prefix) {
    return instance.starts_with(prefix);
}
inline double busiest(double previous, double value) {
    return std::isfinite(value) && value>=0 ? std::max(previous,std::min(value,100.0)) : previous;
}
struct Sample {
    double cpu=-1, ram=-1, gpu=-1, local=-1, shared=-1;
};
class Sampler {
public:
    ~Sampler() { stop(); }
    void start(D3D11Context* gpu=nullptr) {
        if (thread_.joinable()) return;
        ComPtr<IDXGIAdapter3> adapter;
        if (gpu && gpu->device()) {
            ComPtr<IDXGIDevice> device;
            ComPtr<IDXGIAdapter> base;
            if (SUCCEEDED(gpu->device()->QueryInterface(IID_PPV_ARGS(&device))) &&
                SUCCEEDED(device->GetAdapter(&base))) base.As(&adapter);
        }
        thread_=std::jthread([this,adapter](std::stop_token stop) { run(stop,adapter); });
    }
    void stop() {
        if (thread_.joinable()) {
            thread_.request_stop();
            wake_.notify_all();
            thread_.join();
        }
    }
    Sample snapshot() const {
        std::scoped_lock lock(mutex_);
        return sample_;
    }
private:
    void run(std::stop_token stop, const ComPtr<IDXGIAdapter3>& adapter) {
        PDH_HQUERY query=nullptr;
        PDH_HCOUNTER engine=nullptr;
        const std::wstring prefix=L"pid_"+std::to_wstring(GetCurrentProcessId())+L"_";
        // One wildcard query, language-independent. Filter by exact process prefix.
        // On unsupported drivers / counters show unavailable rather than a false zero.
        if (PdhOpenQueryW(nullptr,0,&query)==ERROR_SUCCESS) {
            if (PdhAddEnglishCounterW(query,L"\\GPU Engine(*)\\Utilization Percentage",0,&engine)!=ERROR_SUCCESS)
                engine=nullptr;
        }
        uint64_t lastTime=0,lastCpu=0;
        bool gpuPrimed=false;
        constexpr double mib=1024.*1024.;
        std::vector<std::max_align_t> storage;
        while (!stop.stop_requested()) {
            Sample next;
            const auto now=GetTickCount64();
            FILETIME create{},exit{},kernel{},user{};
            if(GetProcessTimes(GetCurrentProcess(),&create,&exit,&kernel,&user)) {
                const auto ticks=[](FILETIME f){return (uint64_t(f.dwHighDateTime)<<32)+f.dwLowDateTime;};
                const auto used=ticks(kernel)+ticks(user);
                if(lastTime && used>=lastCpu && now>lastTime)
                    next.cpu=cpuPercent(used-lastCpu,now-lastTime,GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
                lastCpu=used; lastTime=now;
            } else lastTime=0;
            PROCESS_MEMORY_COUNTERS counters{};
            if(GetProcessMemoryInfo(GetCurrentProcess(),&counters,sizeof(counters)))
                next.ram=counters.WorkingSetSize/mib;
            if (adapter) {
                DXGI_QUERY_VIDEO_MEMORY_INFO q{};
                if(SUCCEEDED(adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&q))) next.local=q.CurrentUsage/mib;
                if(SUCCEEDED(adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL,&q))) next.shared=q.CurrentUsage/mib;
            }
            if(engine && PdhCollectQueryData(query)==ERROR_SUCCESS) {
                if(gpuPrimed) {
                    DWORD bytes=0,count=0;
                    auto rc=PdhGetFormattedCounterArrayW(engine,PDH_FMT_DOUBLE,&bytes,&count,nullptr);
                    if(rc==PDH_MORE_DATA && bytes && bytes<=16*1024*1024) {
                        storage.resize((bytes+sizeof(std::max_align_t)-1)/sizeof(std::max_align_t));
                        auto* values=reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(storage.data());
                        rc=PdhGetFormattedCounterArrayW(engine,PDH_FMT_DOUBLE,&bytes,&count,values);
                        if(rc==ERROR_SUCCESS) {
                            for(DWORD i=0;i<count;++i) {
                                const auto& item=values[i];
                                if(item.szName && ownEngine(item.szName,prefix) &&
                                   (item.FmtValue.CStatus==PDH_CSTATUS_VALID_DATA || item.FmtValue.CStatus==PDH_CSTATUS_NEW_DATA))
                                    next.gpu=busiest(next.gpu,item.FmtValue.doubleValue);
                            }
                        }
                    }
                }
                gpuPrimed=true;
            } else gpuPrimed=false;
            {
                std::scoped_lock lock(mutex_);
                sample_=next;
            }
            std::unique_lock lock(waitMutex_);
            wake_.wait_for(lock,stop,std::chrono::seconds(1),[] { return false; });
        }
        if(query) PdhCloseQuery(query);
    }
    mutable std::mutex mutex_;
    std::mutex waitMutex_;
    std::condition_variable_any wake_;
    Sample sample_;
    std::jthread thread_;
};
}
}
