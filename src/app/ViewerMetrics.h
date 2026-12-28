#pragma once
#include "app/ProcessMetrics.h"
#include <format>
#include <imgui.h>
namespace xv {
inline metrics::Sampler& viewerMetrics() {
    static metrics::Sampler sampler;
    return sampler;
}
inline std::string metricsText(const metrics::Sample& s) {
    const auto pct=[](double n){return n>=0 ? std::format("{:.1f}%",n) : std::string("--");};
    const auto ram=s.ram>=0 ? std::format("{:.0f} MB",s.ram) : std::string("--");
    return std::format("CPU {} | RAM {} | GPU {}",pct(s.cpu),ram,pct(s.gpu));
}
inline void metricsTooltip(const metrics::Sample& s,bool spanish) {
    if (!ImGui::IsItemHovered()) return;
    ImGui::BeginTooltip();
    ImGui::TextUnformatted(spanish?"Consumo del proceso":"Viewer process usage");
    ImGui::Separator();
    if(s.cpu>=0) ImGui::Text("CPU  %.1f %%",s.cpu);
    if(s.ram>=0) ImGui::Text("RAM  %.1f MiB (working set)",s.ram);
    if(s.gpu>=0) ImGui::Text(spanish?"GPU  %.1f %% (motor mas ocupado)":"GPU  %.1f %% (busiest engine)",s.gpu);
    else ImGui::TextUnformatted(spanish?"GPU: contador no disponible":"GPU: counter unavailable");
    if(s.local>=0) ImGui::Text("GPU local  %.1f MiB",s.local);
    if(s.shared>=0) ImGui::Text(spanish?"GPU no local  %.1f MiB":"GPU non-local  %.1f MiB",s.shared);
    ImGui::Text(spanish?"Interfaz  %.1f FPS":"Interface  %.1f FPS",ImGui::GetIO().Framerate);
    ImGui::TextUnformatted(spanish?"CPU respecto a todos los procesadores logicos.":"CPU relative to all logical processors.");
    ImGui::EndTooltip();
}
}
