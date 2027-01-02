#pragma once
#include "app/App.h"
#include "app/RecordingAutomation.h"
#include "media/NvrRetention.h"
#include "ui/Locale.h"
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <array>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

namespace xv::nvrRetentionUi {
using namespace std::chrono;
using Clock=steady_clock;
inline const char* tr(const char* es,const char* en){return i18n::spanish?es:en;}
struct Job {
    std::atomic_bool cancel{false};std::mutex mutex;
    bool ready=false,preview=false;
    nvrRetention::Policy policy;
    nvrRetention::Plan result;
};
struct State {
    bool requested=false,visible=false,loaded=false;
    std::string account,error;
    std::filesystem::path root;
    nvrRetention::Policy policy,draft;
    std::shared_ptr<Job> job;
    std::optional<nvrRetention::Plan> preview;
    std::deque<nvrRetention::Candidate> queue;
    Clock::time_point nextScan{},lastTick{},planUntil{};
    std::array<char,16> confirmation{};
    size_t removed=0,failed=0;
    bool quotaWarning=false,scanWarning=false;
};
inline State& state(){static State s;return s;}
inline std::filesystem::path file(){return AppConfig::directory()/L"nvr-retention-r59.json";}
inline bool save(const State& s,nvrRetention::Policy policy){
    try{
        const nlohmann::json j={{"account",s.account},{"root",recordingLibrary::utf8(s.root)},
            {"days",policy.days},{"limitGiB",policy.limitGiB}};
        auto path=file(),temp=path;temp+=L".tmp";
        std::filesystem::create_directories(path.parent_path());
        {std::ofstream out(temp,std::ios::binary|std::ios::trunc);out<<j.dump(2);out.close();if(!out)return false;}
        return MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
    }catch(...){return false;}
}
inline void cancel(State& s){if(s.job)s.job->cancel.store(true,std::memory_order_relaxed);s.queue.clear();}
inline void resetDraft(State& s){s.preview.reset();s.confirmation.fill(0);s.error.clear();}
inline void load(App& app){
    auto& s=state();const auto account=app.signedIn()?app.config().account.userId:std::string{};
    const auto root=app.signedIn()?recordingLibrary::absoluteRoot(app.config().recordingsDirectory()):std::filesystem::path{};
    if(s.loaded&&s.account==account&&s.root==root)return;
    cancel(s);resetDraft(s);s.account=account;s.root=root;s.loaded=true;s.policy={};s.draft={};
    s.removed=s.failed=0;s.nextScan=Clock::now()+seconds(60);s.quotaWarning=s.scanWarning=false;
    if(account.empty()||root.empty())return;
    try{
        std::ifstream in(file(),std::ios::binary);const auto j=nlohmann::json::parse(in,nullptr,false);
        if(j.is_object()&&j.value("account",std::string{})==account&&j.value("root",std::string{})==recordingLibrary::utf8(root))
            s.policy=nvrRetention::clamp({j.value("days",0),j.value("limitGiB",0)});
    }catch(...){}
}
inline void start(State& s,nvrRetention::Policy policy,bool preview){
    if(s.job)return;
    auto job=std::make_shared<Job>();job->preview=preview;job->policy=policy;s.job=job;
    try{
        std::thread([job,root=s.root,account=s.account]{
            nvrRetention::Plan result;
            try{result=nvrRetention::plan(root,account,job->policy,&job->cancel);}catch(...){}
            std::scoped_lock lock(job->mutex);job->result=std::move(result);job->ready=true;
        }).detach();
    }catch(...){s.job.reset();s.error=tr("No se pudo iniciar la revisión.","Could not start scan.");}
}
inline void request(){state().requested=true;}
inline bool open(){return state().requested||state().visible;}
inline void tick(App& app,bool blocked){
    auto& s=state();const auto now=Clock::now();
    if(now-s.lastTick<seconds(1))return;s.lastTick=now;load(app);
    blocked=blocked||open()||!app.signedIn()||s.account.empty();
    if(blocked){s.queue.clear();if(s.job&&!s.job->preview)s.job->cancel.store(true,std::memory_order_relaxed);}
    if(s.job){
        auto job=s.job;std::scoped_lock lock(job->mutex);
        if(job->ready){
            if(!job->cancel.load(std::memory_order_relaxed)){
                if(job->preview&&s.visible&&job->policy==s.draft)s.preview=std::move(job->result);
                else if(!job->preview&&!blocked&&job->policy==s.policy){
                    const auto& p=job->result;
                    if(p.safe){
                        for(auto& c:job->result.files)s.queue.push_back(std::move(c));
                        s.planUntil=now+seconds(90);s.scanWarning=false;
                        if(p.aboveLimit&&!p.more&&!s.quotaWarning){
                            automation::notify(app,tr("NVR: el límite no se puede alcanzar sin archivos protegidos, recientes o no verificables.","NVR: storage target cannot be reached without protected, recent or unverified files."));s.quotaWarning=true;
                        }else if(!p.aboveLimit)s.quotaWarning=false;
                    }else if(!s.scanWarning){
                        automation::notify(app,tr("NVR: limpieza suspendida; revisión incompleta o ubicación no segura.","NVR: cleanup skipped; incomplete scan or unsafe location."));s.scanWarning=true;
                    }
                }
            }
            s.job.reset();
        }
    }
    if(blocked||!s.policy.active())return;
    if(!s.queue.empty()){
        if(now>s.planUntil){s.queue.clear();return;}
        // Deletion runs only on the UI thread, one file per tick. No queued
        // cleanup can race a user action changing account, playback or protection.
        auto candidate=std::move(s.queue.front());s.queue.pop_front();
        try{if(nvrRetention::retire(s.root,s.account,candidate))++s.removed;else ++s.failed;}catch(...){++s.failed;}
        return;
    }
    if(!s.job&&now>=s.nextScan){s.nextScan=now+minutes(5);start(s,s.policy,false);}
}
inline void draw(App& app){
    auto& s=state();
    if(s.requested){
        s.requested=false;load(app);
        if(app.signedIn()&&!s.visible){cancel(s);s.visible=true;s.draft=s.policy;resetDraft(s);ImGui::OpenPopup("##nvrRetention");}
    }
    if(!s.visible)return;
    const auto viewport=ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(800.f,viewport->WorkSize.x-28),std::min(570.f,viewport->WorkSize.y-28)),ImGuiCond_Appearing);
    if(!ImGui::BeginPopupModal("##nvrRetention",nullptr,ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar)){cancel(s);s.visible=false;return;}
    if(!app.signedIn()||s.account!=app.config().account.userId||s.root!=recordingLibrary::absoluteRoot(app.config().recordingsDirectory())){
        cancel(s);s.visible=false;ImGui::CloseCurrentPopup();ImGui::EndPopup();return;
    }
    ImGui::TextUnformatted(tr("Retención de grabaciones continuas","Continuous recording retention"));
    ImGui::TextColored(ImVec4(1,.6f,.2f,1),"%s",s.policy.active()?tr("Borrado automático activado","Automatic deletion enabled"):tr("Borrado automático desactivado","Automatic deletion disabled"));
    ImGui::TextWrapped("%s: %s",tr("Carpeta autorizada","Authorized folder"),recordingLibrary::utf8(s.root/nvr::folderName).c_str());
    ImGui::TextWrapped("%s",tr("Solo MKV continuos de esta cuenta en esta carpeta local. El borrado es permanente, no pasa por la papelera. Nunca borra archivos protegidos, abiertos o modificados en la última hora.","Only continuous MKVs of this account in this local folder. Deletion is permanent, not Recycle Bin. Never deletes protected, open or last-hour files."));
    ImGui::Separator();
    bool changed=false;ImGui::BeginDisabled(bool(s.job));
    changed|=ImGui::InputInt(tr("Conservar días (0 = sin límite)","Keep days (0 = unlimited)"),&s.draft.days);
    changed|=ImGui::InputInt(tr("Objetivo máximo (GiB; 0 = sin límite)","Storage target (GiB; 0 = unlimited)"),&s.draft.limitGiB);
    s.draft=nvrRetention::clamp(s.draft);if(changed)resetDraft(s);
    ImGui::TextWrapped("%s",tr("Se eliminan los más antiguos primero según la última modificación. Revisión cada 5 minutos, hasta 50 archivos por revisión. Los protegidos o recientes pueden superar el objetivo; la reserva de espacio libre sigue vigente.","Oldest files first by last modification. Reviewed every 5 minutes, up to 50 files per scan. Protected or recent files may exceed the target; the free-space reserve remains in effect."));
    if(ImGui::Button(tr("Revisar sin borrar","Preview without deleting"))){resetDraft(s);start(s,s.draft,true);}
    ImGui::EndDisabled();
    if(s.job)ImGui::TextDisabled("%s",tr("Revisando archivos...","Scanning files..."));
    if(s.preview){
        const auto& p=*s.preview;
        if(!p.safe)ImGui::TextColored(ImVec4(1,.5f,.2f,1),"%s",tr("Revisión no segura o incompleta. No se puede activar.","Unsafe or incomplete scan. Cannot enable."));
        else{
            ImGui::Text("%s: %zu (%.2f GiB)",tr("Primer lote que se borraría","First batch that would be deleted"),p.files.size(),double(p.bytes)/nvr::gib);
            ImGui::Text("%s: %zu    %s: %zu",tr("Protegidos","Protected"),p.protectedCount,tr("Omitidos","Skipped"),p.skipped);
            if(p.more)ImGui::TextDisabled("%s",tr("Hay más candidatos en lotes posteriores.","More candidates in later batches."));
            if(p.aboveLimit)ImGui::TextDisabled("%s",tr("El objetivo no se alcanzaría con este lote.","This batch would not reach the target."));
        }
    }
    ImGui::Separator();
    ImGui::Text("%s: %zu    %s: %zu",tr("Eliminados en esta sesión","Deleted this session"),s.removed,tr("No eliminados","Not deleted"),s.failed);
    ImGui::TextWrapped("%s",tr("Protege segmentos desde la línea temporal (atributo de solo lectura de Windows). Para activar o cambiar el borrado, revisa y escribe BORRAR.","Protect segments in the timeline (Windows read-only attribute). To enable or change deletion, preview and type DELETE."));
    if(s.draft.active())ImGui::InputText("##confirmDelete",s.confirmation.data(),s.confirmation.size());
    const bool confirmed=!s.draft.active()||(s.preview&&s.preview->safe&&!s.job&&
        std::string_view(s.confirmation.data())==tr("BORRAR","DELETE"));
    ImGui::BeginDisabled(!confirmed||bool(s.job));
    if(ImGui::Button(s.draft.active()?tr("Activar borrado permanente","Enable permanent deletion"):tr("Guardar desactivado","Save disabled"))){
        if(save(s,s.draft)){cancel(s);s.policy=s.draft;s.nextScan=Clock::now()+seconds(60);s.visible=false;ImGui::CloseCurrentPopup();}
        else s.error=tr("No se pudieron guardar los ajustes.","Could not save settings.");
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if(ImGui::Button(tr("Desactivar ahora","Disable now"))){
        if(save(s,{})){cancel(s);s.policy={};s.draft={};s.visible=false;ImGui::CloseCurrentPopup();}
        else s.error=tr("No se pudieron guardar los ajustes.","Could not save settings.");
    }
    ImGui::SameLine();
    if(ImGui::Button(tr("Cerrar","Close"))||ImGui::IsKeyPressed(ImGuiKey_Escape,false)){cancel(s);s.visible=false;ImGui::CloseCurrentPopup();}
    if(!s.error.empty())ImGui::TextWrapped("%s",s.error.c_str());
    ImGui::EndPopup();
}
}
