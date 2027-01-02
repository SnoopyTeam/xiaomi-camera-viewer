#pragma once
#include "app/App.h"
#include "app/RecordingAutomation.h"
#include "media/NvrStorage.h"
#include "ui/Locale.h"
#include <imgui.h>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace xv::nvrStorageUi {
inline const char* tr(const char* es,const char* en){return i18n::spanish?es:en;}
struct Job {
    std::atomic_bool cancel{false};
    std::mutex mutex;
    bool ready=false;
    nvrStorage::Result result;
};
struct State {
    bool requested=false,visible=false,refresh=false;
    std::string account;
    std::filesystem::path root;
    std::shared_ptr<Job> job;
    std::optional<nvrStorage::Result> result;
};
inline State& state(){static State s;return s;}
inline void request(){state().requested=true;}
inline bool open(){return state().requested||state().visible;}
inline void cancel(State& s){if(s.job)s.job->cancel.store(true,std::memory_order_relaxed);}
inline void close(State& s){cancel(s);s.visible=false;s.refresh=false;s.result.reset();ImGui::CloseCurrentPopup();}
inline void start(State& s){
    if(s.job)return;
    auto job=std::make_shared<Job>();s.job=job;s.refresh=false;
    try{
        std::thread([job,root=s.root,account=s.account]{
            nvrStorage::Result result;
            try{result=nvrStorage::scan(root,account,&job->cancel);}
            catch(...){result.unavailable=true;}
            std::scoped_lock lock(job->mutex);job->result=std::move(result);job->ready=true;
        }).detach();
    }catch(...){s.job.reset();nvrStorage::Result result;result.unavailable=true;s.result=std::move(result);}
}
inline std::string sizeText(uint64_t bytes){
    if(bytes>=nvr::gib)return std::format("{:.2f} GiB",double(bytes)/nvr::gib);
    return std::format("{:.1f} MiB",double(bytes)/(1024*1024));
}
inline void row(const char* name,const nvrStorage::Stats& stats){
    ImGui::TableNextRow();ImGui::TableSetColumnIndex(0);ImGui::TextUnformatted(name);
    ImGui::TableSetColumnIndex(1);ImGui::TextUnformatted(sizeText(stats.bytes).c_str());
    ImGui::TableSetColumnIndex(2);ImGui::TextUnformatted(sizeText(stats.recentBytes).c_str());
    ImGui::TableSetColumnIndex(3);ImGui::Text("%zu",stats.files);
}
inline void draw(App& app){
    auto& s=state();
    if(s.job){
        auto job=s.job;
        std::scoped_lock lock(job->mutex);
        if(job->ready){
            if(s.visible&&!job->cancel.load(std::memory_order_relaxed))s.result=std::move(job->result);
            s.job.reset();
        }
    }
    if(s.requested){
        s.requested=false;
        if(app.signedIn()&&!s.visible){
            s.account=app.config().account.userId;s.root=app.config().recordingsDirectory();
            s.visible=true;s.refresh=true;s.result.reset();ImGui::OpenPopup("##nvrStorage");
        }
    }
    if(!s.visible)return;
    const auto viewport=ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(850.f,viewport->WorkSize.x-28),std::min(590.f,viewport->WorkSize.y-28)),ImGuiCond_Appearing);
    if(!ImGui::BeginPopupModal("##nvrStorage",nullptr,ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar)){
        cancel(s);s.visible=false;s.result.reset();return;
    }
    if(!app.signedIn()||s.account!=app.config().account.userId||s.root!=app.config().recordingsDirectory()){
        close(s);ImGui::EndPopup();return;
    }
    if(s.refresh&&!s.job)start(s);
    ImGui::TextUnformatted(tr("Almacenamiento de grabación continua","Continuous recording storage"));
    ImGui::SameLine();
    if(ImGui::Button(tr("Cerrar##storage","Close##storage"))||ImGui::IsKeyPressed(ImGuiKey_Escape,false)){
        close(s);ImGui::EndPopup();return;
    }
    ImGui::SameLine();ImGui::BeginDisabled(bool(s.job));
    if(ImGui::Button(tr("Actualizar","Refresh"))){s.refresh=true;s.result.reset();}
    ImGui::EndDisabled();
    ImGui::Separator();
    if(s.job||s.refresh)ImGui::TextDisabled("%s",tr("Calculando almacenamiento en segundo plano...","Scanning storage in background..."));
    if(s.result){
        const auto& r=*s.result;
        automation::load(app);
        const auto& prefs=automation::state().prefs;
        const int reserve=std::max(prefs.continuousReserve,prefs.diskGiB);
        if(r.diskKnown){
            ImGui::Text("%s: %s / %s",tr("Espacio libre del volumen","Volume free space"),sizeText(r.free).c_str(),sizeText(r.capacity).c_str());
            if(r.capacity){
                const float used=float(1.-std::min(1.,double(r.free)/double(r.capacity)));
                ImGui::ProgressBar(used,ImVec2(-1,0));
            }
            ImGui::Text("%s: %d GiB    %s: %s",tr("Reserva NVR","NVR reserve"),reserve,
                tr("Disponible hasta la reserva","Available before reserve"),sizeText(nvrStorage::available(r.free,reserve)).c_str());
            if(r.free<=uint64_t(reserve)*nvr::gib)ImGui::TextColored(ImVec4(1,.6f,.2f,1),"%s",tr("Reserva alcanzada: no hay margen de grabación continua.","Reserve reached: no continuous recording headroom."));
        }else ImGui::TextDisabled("%s",tr("Espacio libre no disponible","Free space unavailable"));
        ImGui::Text("%s: %s    %s: %s",tr("Total NVR de esta cuenta","NVR total for this account"),sizeText(r.total.bytes).c_str(),
            tr("Archivos modificados en 24 h","Files modified in 24 h"),sizeText(r.total.recentBytes).c_str());
        if(const auto hours=nvrStorage::estimatedHours(r,reserve)){
            ImGui::Text("%s: %.1f h (%.1f %s)",tr("Autonomía orientativa","Estimated headroom"),*hours,*hours/24.,tr("días","days"));
            ImGui::TextWrapped("%s",tr("Si se repite el volumen de archivos modificados en las últimas 24 h; otras escrituras pueden reducirlo.","If the last 24 h volume of modified files repeats; other writes may reduce it."));
        }else ImGui::TextDisabled("%s",tr("Autonomía: sin historial suficiente o lectura incompleta.","Headroom: insufficient history or incomplete scan."));
        if(!r.complete())ImGui::TextColored(ImVec4(1,.6f,.2f,1),"%s (%zu)",tr("Lectura parcial; el total puede ser inferior al real","Partial scan; total may be lower than actual"),r.skipped);
        ImGui::Separator();
        if(ImGui::BeginTable("##storageTable",4,ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_ScrollY,ImVec2(0,std::max(80.f,ImGui::GetContentRegionAvail().y-76)))){
            ImGui::TableSetupColumn(tr("Cámara / lente","Camera / lens"),ImGuiTableColumnFlags_WidthStretch,2.f);
            ImGui::TableSetupColumn(tr("Espacio","Space"),ImGuiTableColumnFlags_WidthStretch,1.f);
            ImGui::TableSetupColumn(tr("Últimas 24 h*","Last 24 h*"),ImGuiTableColumnFlags_WidthStretch,1.f);
            ImGui::TableSetupColumn(tr("Archivos","Files"),ImGuiTableColumnFlags_WidthStretch,.7f);
            ImGui::TableSetupScrollFreeze(0,1);ImGui::TableHeadersRow();
            std::set<std::string> seen;
            for(const auto& c:app.config().cameras){
                const auto hash=nvrStorage::lensHash(automation::key(c));if(!seen.insert(hash).second)continue;
                const auto it=r.lenses.find(hash);
                row(c.label().c_str(),it==r.lenses.end()?nvrStorage::Stats{}:it->second);
            }
            nvrStorage::Stats other;
            for(const auto& [hash,stats]:r.lenses)if(!seen.contains(hash))other.merge(stats);
            if(other.files)row(tr("Otras lentes de esta cuenta","Other lenses in this account"),other);
            ImGui::EndTable();
        }
        ImGui::TextWrapped("%s",tr("* Tamaño observado de archivos MKV continuos, incluso los abiertos; fecha de modificación de Windows. No es el total de otras grabaciones.","* Observed continuous MKV file sizes, including open files; Windows modified time. Excludes other recordings."));
    }
    ImGui::TextDisabled("%s",tr("Solo lectura. No se elimina ningún archivo.","Read-only. No files are deleted."));
    ImGui::EndPopup();
}
}
