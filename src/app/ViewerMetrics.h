#pragma once
#include "render/D3D11Context.h"
#include "app/Log.h"
#include <dxgi1_4.h>
#include <psapi.h>
#include <format>
#include <imgui.h>
#pragma comment(lib,"psapi.lib")
namespace xv {
inline void viewerMetrics(D3D11Context& gpu, size_t live, bool spanish) {
    static ULONGLONG last=0, lastCpu=0, logged=0;
    static double cpu=-1, ram=-1, local=-1, shared=-1;
    const auto now=GetTickCount64();
    if (!last || now-last>=2000) {
        FILETIME create{},exit{},kernel{},user{};
        if (GetProcessTimes(GetCurrentProcess(),&create,&exit,&kernel,&user)) {
            auto ticks=[](FILETIME f){return (ULONGLONG(f.dwHighDateTime)<<32)+f.dwLowDateTime;};
            const auto used=ticks(kernel)+ticks(user);
            if(last && now>last) cpu=double(used-lastCpu)/(100.0*(now-last)*std::max<DWORD>(1,GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
            lastCpu=used;
        }
        last=now;
        PROCESS_MEMORY_COUNTERS counters{};
        constexpr double mb=1024.*1024.;
        if(GetProcessMemoryInfo(GetCurrentProcess(),&counters,sizeof(counters))) ram=counters.WorkingSetSize/mb;
        ComPtr<IDXGIDevice> device;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIAdapter3> info;
        local=shared=-1;
        if(gpu.device() && SUCCEEDED(gpu.device()->QueryInterface(IID_PPV_ARGS(&device))) &&
            SUCCEEDED(device->GetAdapter(&adapter)) && SUCCEEDED(adapter.As(&info))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO q{};
            if(SUCCEEDED(info->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&q))) local=q.CurrentUsage/mb;
            if(SUCCEEDED(info->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL,&q))) shared=q.CurrentUsage/mb;
        }
        if (cpu>=0 && live && (!logged || now-logged>=30000)) {
            XV_INFO("R17 live={} CPU={:.1f}% working-set={:.1f}MiB GPU-local={:.1f}MiB GPU-nonlocal={:.1f}MiB UI={:.1f}fps",
                live,cpu,ram,local,shared,ImGui::GetIO().Framerate);
            logged=now;
        }
    }
    if (!ImGui::IsItemHovered()) return;
    ImGui::BeginTooltip();
    ImGui::TextUnformatted(spanish?"R17 · Rendimiento del visor":"R17 · Viewer performance");
    ImGui::Separator();
    if(cpu>=0) ImGui::Text("CPU  %.1f %%",cpu);
    if(ram>=0) ImGui::Text("RAM  %.1f MiB",ram);
    if(local>=0) ImGui::Text("GPU local  %.1f MiB",local);
    if(shared>=0) ImGui::Text(spanish?"GPU no local  %.1f MiB":"GPU non-local  %.1f MiB",shared);
    ImGui::Text(spanish?"Interfaz  %.1f FPS":"Interface  %.1f FPS",ImGui::GetIO().Framerate);
    ImGui::EndTooltip();
}
}
