#pragma once
#include "app/App.h"
#include "media/NvrTimeline.h"
#include "media/NvrRetention.h"
#include "ui/Locale.h"
#include <imgui.h>
#include <shellapi.h>
#include <cstdio>
#include <future>
#include <memory>

namespace xv::nvrTimelineUi {
inline const char* tr(const char* es,const char* en){return i18n::spanish?es:en;}
inline std::string key(const CameraConfig& c){return c.did+"|"+(c.channel.empty()?"0":c.channel);}
struct State {
    bool requested=false,visible=false;
    std::array<char,16> date{},time{};
    std::string lens,account,loadedLens,error;
    std::filesystem::path root;
    std::shared_ptr<std::atomic_bool> cancel;
    std::future<nvrTimeline::Result> pending;
    nvrTimeline::Result result;
    int64_t selected=0;
};
inline void selectTime(State& s,int64_t value){
    s.selected=value;
    std::snprintf(s.time.data(),s.time.size(),"%s",nvrTimeline::localTime(value).c_str());
}
inline State& state(){static State s;return s;}
inline bool open(){return state().visible||state().requested;}
inline void request(){state().requested=true;}
inline void cancel(State& s){if(s.cancel)s.cancel->store(true,std::memory_order_relaxed);}
inline std::vector<std::filesystem::path> activeFiles(App& app) {
    std::vector<std::filesystem::path> result;
    for(const auto& stream:app.streams())if(stream->worker){
        const auto active=stream->worker->status().recordingFullPath;
        if(!active.empty())result.push_back(recordingLibrary::absoluteRoot(active));
    }
    return result;
}
inline void start(State& s,App& app) {
    if(s.pending.valid()||s.lens.empty())return;
    const auto day=nvrTimeline::parseDay(s.date.data());
    if(!day){s.error=tr("Fecha no válida. Usa AAAA-MM-DD.","Invalid date. Use YYYY-MM-DD.");return;}
    const bool retain=s.loadedLens==s.lens&&s.result.day.date==day->date&&
        s.selected>=day->begin&&s.selected<day->end;
    const auto previous=s.selected;
    s.error.clear();s.result={};s.loadedLens=s.lens;s.selected=retain?previous:day->begin;
    if(!retain&&day->date==nvrTimeline::today()){
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        s.selected=std::clamp(now,day->begin,day->end-1);
    }
    selectTime(s,s.selected);
    s.cancel=std::make_shared<std::atomic_bool>(false);
    try {
        s.pending=std::async(std::launch::async,[root=s.root,account=s.account,lens=s.lens,day=*day,active=activeFiles(app),flag=s.cancel]{
            return nvrTimeline::scan(root,account,lens,day,active,flag.get());
        });
    } catch(...) {s.error=tr("No se pudo iniciar la búsqueda.","Could not start search.");}
}
inline void draw(App& app) {
    auto& s=state();
    if(s.pending.valid()&&s.pending.wait_for(std::chrono::seconds(0))==std::future_status::ready){
        try{auto r=s.pending.get();if(s.cancel&&!s.cancel->load())s.result=std::move(r);}
        catch(...){s.error=tr("No se pudo leer el índice.","Could not read the index.");}
    }
    if(s.requested&&!s.pending.valid()){
        s.requested=false;
        if(!s.visible&&!s.pending.valid()&&app.signedIn()){
            const bool retain=s.account==app.config().account.userId&&s.root==app.config().recordingsDirectory()&&
                std::any_of(app.config().cameras.begin(),app.config().cameras.end(),[&](const auto& c){return key(c)==s.lens;})&&
                nvrTimeline::parseDay(s.date.data()).has_value();
            s.visible=true;s.account=app.config().account.userId;s.root=app.config().recordingsDirectory();
            if(!retain){
                s.lens=app.config().cameras.empty()?std::string{}:key(app.config().cameras.front());
                std::snprintf(s.date.data(),s.date.size(),"%s",nvrTimeline::today().c_str());
                s.result={};s.loadedLens.clear();
            }
            s.error.clear();
            ImGui::OpenPopup("##nvrTimeline");start(s,app);
        }
    }
    if(!s.visible)return;
    const auto viewport=ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(1050.f,viewport->WorkSize.x-28),std::min(640.f,viewport->WorkSize.y-28)),ImGuiCond_Appearing);
    if(!ImGui::BeginPopupModal("##nvrTimeline",nullptr,ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar)){
        s.visible=false;cancel(s);return;
    }
    if(!app.signedIn()||s.account!=app.config().account.userId||s.root!=app.config().recordingsDirectory()){
        cancel(s);s.visible=false;ImGui::CloseCurrentPopup();ImGui::EndPopup();return;
    }
    ImGui::TextUnformatted(tr("Línea temporal · Grabación continua","Timeline · Continuous recording"));
    ImGui::SameLine();
    if(ImGui::Button(tr("Cerrar##nvr","Close##nvr"))||ImGui::IsKeyPressed(ImGuiKey_Escape,false)){
        cancel(s);s.visible=false;ImGui::CloseCurrentPopup();ImGui::EndPopup();return;
    }
    ImGui::Separator();
    const bool busy=s.pending.valid();
    ImGui::BeginDisabled(busy);
    const auto& cameras=app.config().cameras;
    std::string label=tr("Seleccionar cámara","Select camera");
    bool valid=false;
    for(const auto& c:cameras)if(key(c)==s.lens){label=c.label();valid=true;break;}
    ImGui::SetNextItemWidth(std::min(365.f,ImGui::GetContentRegionAvail().x));
    bool changed=false;
    if(ImGui::BeginCombo("##nvrCamera",label.c_str())){
        for(size_t i=0;i<cameras.size();++i){
            ImGui::PushID(int(i));const auto& c=cameras[i];
            if(ImGui::Selectable(c.label().c_str(),s.lens==key(c))){s.lens=key(c);changed=true;}
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();ImGui::SetNextItemWidth(125);
    if(ImGui::InputText("##nvrDate",s.date.data(),s.date.size(),ImGuiInputTextFlags_EnterReturnsTrue))changed=true;
    ImGui::SameLine();if(ImGui::Button(tr("Hoy","Today"))){std::snprintf(s.date.data(),s.date.size(),"%s",nvrTimeline::today().c_str());changed=true;}
    ImGui::SameLine();if(ImGui::Button(tr("Buscar / Actualizar","Search / Refresh")))changed=true;
    if(changed)start(s,app);
    ImGui::EndDisabled();
    if(s.pending.valid())ImGui::TextUnformatted(tr("Leyendo segmentos cerrados...","Reading finished segments..."));
    else if(!s.error.empty())ImGui::TextWrapped("%s",s.error.c_str());
    const auto& r=s.result;
    if(!s.pending.valid()&&valid&&s.loadedLens==s.lens&&r.day.date==s.date.data()&&r.day.end>r.day.begin){
        ImGui::Text("%zu %s",r.clips.size(),tr("segmentos","segments"));
        if(r.skipped||r.limited||r.unavailable)ImGui::TextDisabled("%s: %zu%s",tr("Omitidos (abiertos o no válidos)","Skipped (open or invalid)"),r.skipped,(r.limited||r.unavailable)?tr(" · Índice parcial"," · Partial index"):"");
        const auto total=r.day.end-r.day.begin;
        const float width=std::max(40.f,ImGui::GetContentRegionAvail().x-4.f);
        ImGui::InvisibleButton("##nvrBar",ImVec2(width,60));
        const auto p=ImGui::GetItemRectMin();
        auto x=[&](int64_t t){return p.x+width*float(double(std::clamp(t,r.day.begin,r.day.end)-r.day.begin)/double(total));};
        auto* dl=ImGui::GetWindowDrawList();
        dl->AddRectFilled(p,ImVec2(p.x+width,p.y+29),IM_COL32(48,52,60,255),4);
        for(const auto& c:r.clips){
            float a=x(c.begin),b=x(c.end);
            dl->AddRectFilled(ImVec2(a,p.y+2),ImVec2(std::min(p.x+width,std::max(a+1.f,b)),p.y+27),IM_COL32(59,157,122,255));
        }
        for(int64_t t=r.day.begin;t<r.day.end;t+=3600000){
            const auto v=x(t);dl->AddLine(ImVec2(v,p.y+29),ImVec2(v,p.y+35),IM_COL32(135,142,151,255));
            if((t-r.day.begin)%10800000==0)dl->AddText(ImVec2(v,p.y+37),IM_COL32(185,190,197,255),nvrTimeline::localTime(t).substr(0,5).c_str());
        }
        if(ImGui::IsItemActive()&&ImGui::IsMouseDown(ImGuiMouseButton_Left)){
            selectTime(s,r.day.begin+int64_t(std::clamp((ImGui::GetIO().MousePos.x-p.x)/width,0.f,1.f)*double(total-1)));
        }
        s.selected=std::clamp(s.selected,r.day.begin,r.day.end-1);
        dl->AddLine(ImVec2(x(s.selected),p.y),ImVec2(x(s.selected),p.y+35),IM_COL32(255,215,95,255),2);
        int sec=int((s.selected-r.day.begin)/1000);
        ImGui::SetNextItemWidth(-1);
        if(ImGui::SliderInt("##nvrTime",&sec,0,int((total-1)/1000),"",ImGuiSliderFlags_AlwaysClamp))selectTime(s,r.day.begin+int64_t(sec)*1000);
        ImGui::Text("%s: %s",tr("Hora seleccionada","Selected time"),nvrTimeline::localTime(s.selected,true).c_str());
        ImGui::SetNextItemWidth(125);
        const bool entered=ImGui::InputText("##nvrClock",s.time.data(),s.time.size(),ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if(ImGui::Button(tr("Ir a hora","Go to time"))||entered){
            const auto time=nvrTimeline::timeAt(r.day,s.time.data(),s.selected);
            if(time){selectTime(s,*time);s.error.clear();}
            else s.error=tr("Hora no válida. Usa HH:MM:SS.","Invalid time. Use HH:MM:SS.");
        }
        const auto* c=nvrTimeline::at(r,s.selected);
        if(!c)ImGui::TextDisabled("%s",tr("No hay un segmento cerrado a esta hora.","No finished segment at this time."));
        else ImGui::Text("%s – %s",nvrTimeline::localTime(c->begin).c_str(),nvrTimeline::localTime(c->end).c_str());
        auto usable=[&](){
            if(!c)return std::filesystem::path{};
            const auto file=recordingLibrary::resolve(s.root,c->relative);
            if(file.empty())return file;
            const auto active=activeFiles(app);
            for(const auto& a:active)if(_wcsicmp(a.c_str(),file.c_str())==0)return std::filesystem::path{};
            return file;
        };
        ImGui::BeginDisabled(!c);
        if(ImGui::Button(tr("Abrir externamente (desde inicio)","Open externally (from start)"))){
            const auto file=usable();
            if(file.empty()||reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",file.c_str(),nullptr,nullptr,SW_SHOWNORMAL))<=32)
                s.error=tr("El archivo ya no está disponible o no hay reproductor asociado.","File no longer available or no associated player.");
        }
        ImGui::SameLine();
        if(ImGui::Button(tr("Reproducir desde esta hora","Play from this time"))){
            const auto file=usable();
            if(file.empty())s.error=tr("El archivo ya no está disponible.","File no longer available.");
            else if(app.requestNvrPlayback(s.root,r.clips,size_t(c-r.clips.data()),s.selected-c->begin)){
                s.visible=false;ImGui::CloseCurrentPopup();
            }else s.error=tr("No se puede iniciar la reproducción en este momento.","Playback cannot be started right now.");
        }
        ImGui::EndDisabled();
        if(c){
            const auto sealed=nvrRetention::protectedFile(s.root,s.account,c->relative);
            if(sealed){
                ImGui::SameLine();
                if(ImGui::Button(*sealed?tr("Quitar protección","Unprotect"):tr("Proteger segmento","Protect segment"))){
                    if(usable().empty()||!nvrRetention::protect(s.root,s.account,c->relative,!*sealed))
                        s.error=tr("No se pudo cambiar la protección: archivo abierto o ubicación no admitida.","Cannot change protection: open file or unsupported location.");
                    else s.error.clear();
                }
                if(*sealed){ImGui::SameLine();ImGui::TextColored(ImVec4(.4f,.8f,.55f,1),"%s",tr("Protegido","Protected"));}
                ImGui::SetItemTooltip("%s",tr("Protección persistente con atributo de solo lectura de Windows.","Persistent protection using the Windows read-only attribute."));
            }
        }
        ImGui::TextWrapped("%s",tr("Ambos reproductores mantienen el directo y las grabaciones. El interno continúa entre segmentos consecutivos.","Both players keep live streams and recording active. Built-in playback continues between consecutive segments."));
        if(s.visible&&ImGui::BeginChild("##nvrSegments",ImVec2(0,0),true)){
            for(size_t i=0;i<r.clips.size();++i){
                const auto& clip=r.clips[i];
                auto text=std::format("{} – {}  ({:.1f} min)##{}",nvrTimeline::localTime(clip.begin,true),nvrTimeline::localTime(clip.end),(clip.end-clip.begin)/60000.,i);
                if(ImGui::Selectable(text.c_str(),c==&clip))selectTime(s,std::max(clip.begin,r.day.begin));
            }
        }
        if(s.visible)ImGui::EndChild();
    }else if(!s.pending.valid()&&s.error.empty())ImGui::TextDisabled("%s",tr("Selecciona una cámara y pulsa Buscar.","Select a camera and press Search."));
    ImGui::EndPopup();
}
}
