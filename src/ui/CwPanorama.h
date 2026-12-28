#pragma once
#include "app/App.h"
#include "ui/Locale.h"
#include "ui/VideoZoom.h"
#include <imgui_impl_dx11.h>

namespace xv::wide {
inline bool supported(const CameraConfig& c) {
    return c.model=="chuangmi.camera.075ae1" && !c.did.empty();
}
struct Settings {
    bool enabled=false;
    int overlap=50, shift=0, blend=12; // thousandths of one lens
    float width() const { return 2.f-overlap*.001f; }
    float height() const { return 1.f-std::abs(shift)*.001f; }
    float seam() const { return width()*.5f; }
    float fade() const { return std::min(blend,overlap)*.001f; }
};
inline std::wstring section(const CameraConfig& c) {
    std::wstring id=L"CW100-";
    for(unsigned char b:c.did) id+=std::format(L"{:02x}",b);
    return id;
}
inline const auto& file() {
    static const auto path=AppConfig::directory()/L"cw100-view.ini";
    return path;
}
inline Settings& settings(const CameraConfig& c) {
    static std::unordered_map<std::string,Settings> all;
    auto [it, fresh]=all.try_emplace(c.did);
    Settings& s=it->second;
    if(fresh) {
        auto id=section(c);
        auto read=[&](const wchar_t* key,int d,int lo,int hi){
            return std::clamp(int(GetPrivateProfileIntW(id.c_str(),key,d,file().c_str())),lo,hi);
        };
        s.enabled=read(L"enabled",0,0,1)!=0;
        s.overlap=read(L"overlap",50,0,300);
        s.shift=read(L"offset",150,0,300)-150;
        s.blend=read(L"blend",12,0,60);
    }
    return s;
}
inline void save(const CameraConfig& c, const Settings& s) {
    auto id=section(c);
    auto put=[&](const wchar_t* key,int n){
        WritePrivateProfileStringW(id.c_str(),key,std::to_wstring(n).c_str(),file().c_str());
    };
    put(L"enabled",s.enabled); put(L"overlap",s.overlap);
    put(L"offset",s.shift+150); put(L"blend",s.blend);
}
inline bool controls(const CameraConfig& c) {
    auto& s=settings(c);
    bool es=i18n::spanish;
    bool changed=ImGui::Checkbox(es?"Panorámica":"Panorama",&s.enabled);
    if(changed) save(c,s);
    if(s.enabled) {
        ImGui::SameLine();
        if(ImGui::Button(es?"Ajustar":"Align")) ImGui::OpenPopup("##cw-align");
        if(ImGui::BeginPopup("##cw-align")) {
            ImGui::TextUnformatted(es?"Alineación de la CW100":"CW100 alignment");
            ImGui::Separator();
            auto slider=[](const char* label,int& n,float lo,float hi) {
                float v=n*.1f;
                ImGui::SetNextItemWidth(225);
                if(ImGui::SliderFloat(label,&v,lo,hi,"%.1f%%",ImGuiSliderFlags_AlwaysClamp))
                    n=int(std::lround(v*10.f));
                return ImGui::IsItemDeactivatedAfterEdit();
            };
            bool edited=slider(es?"Solape":"Overlap",s.overlap,0,30);
            edited|=slider(es?"Altura derecha":"Right height",s.shift,-15,15);
            edited|=slider(es?"Fundido":"Blend",s.blend,0,6);
            if(ImGui::Button(es?"Restablecer":"Reset")) {s=Settings{};s.enabled=true;edited=true;}
            ImGui::SameLine();
            if(ImGui::Button(es?"Listo":"Done")) { edited=true; ImGui::CloseCurrentPopup(); }
            if(edited) save(c,s);
            ImGui::EndPopup();
        }
    }
    return changed && s.enabled;
}
// Normalized coordinates use one lens width and height as the unit.
// Render only the part inside the zoomed viewport. Crossfade at the seam.
inline void compose(ImDrawList* dl, ImTextureID left, ImTextureID right,
                    ImVec2 pos,ImVec2 size,const Settings& s,const VideoCrop& z) {
    const float x0=z.x*s.width(), span=z.span()*s.width(), mid=s.seam();
    const float edge=mid-s.fade()*.5f, end=mid+s.fade()*.5f;
    const auto x=[&](float t){return pos.x+(t-x0)*size.x/span;};
    auto part=[&](bool r,float a,float b,bool ramp) {
        a=std::max(a,x0); b=std::min(b,x0+span);
        if(b<=a) return;
        const float u=r?s.width()-1.f:0.f;
        const float v=std::max(0,r?-s.shift:s.shift)*.001f+z.y*s.height();
        const int before=dl->VtxBuffer.Size;
        dl->AddImage(r?right:left,{x(a),pos.y},{x(b),pos.y+size.y},
            {a-u,v},{b-u,v+z.span()*s.height()});
        if(ramp) for(int i=before;i<dl->VtxBuffer.Size;++i) {
            auto& vert=dl->VtxBuffer[i];
            const float alpha=std::clamp((vert.pos.x-x(edge))/(x(end)-x(edge)),0.f,1.f);
            vert.col=IM_COL32(255,255,255,int(alpha*255.f+.5f));
        }
    };
    part(false,0,end,false);
    if(end>edge) part(true,edge,end,true);
    part(true,end,s.width(),false);
}
inline void draw(App& app,const CameraConfig& c,VideoFrameTexture& first,VideoFrameTexture& other,
                 ImVec2 area,bool live,bool& active,bool& reset,ImDrawCallback sampler) {
    auto& s=settings(c);
    const bool reverse=c.channel=="1";
    auto& l=reverse?other:first;
    auto& r=reverse?first:other;
    const float aspect=s.width()*l.width()/(s.height()*std::max(1u,l.height()));
    const float w=std::min(area.x,area.y*aspect);
    if(w<1.f) return;
    ImVec2 size(w,w/aspect), p=ImGui::GetCursorScreenPos();
    p.x+=(area.x-size.x)*.5f; p.y+=(area.y-size.y)*.5f;
    bool hover=ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
        ImGui::IsMouseHoveringRect(p,{p.x+size.x,p.y+size.y});
    auto z=videoZoom(std::string(live?"pano-live/":"pano-sd/")+c.did,p,size,
                     app.config().liveViewZoom,hover,reset);
    active=z.scale>1.f;
    auto* dl=ImGui::GetWindowDrawList();
    dl->AddCallback(sampler,app.gpu().mipSampler());
    compose(dl,reinterpret_cast<ImTextureID>(l.view()),reinterpret_cast<ImTextureID>(r.view()),p,size,s,z);
    dl->AddCallback(ImGui::GetPlatformIO().DrawCallback_ResetRenderState,nullptr);
    zoomBadge(p,z.scale);
}
}
