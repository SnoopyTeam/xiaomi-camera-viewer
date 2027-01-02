#pragma once
#include "app/App.h"
#include "app/MotionEvents.h"
#include "media/AutomationPolicy.h"
#include "media/ContinuousRecording.h"
#include "media/RecordingPolicy.h"
#include "media/RecordingWatch.h"
#include "ui/Locale.h"
#include "util/Encoding.h"
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <windows.h>
#include <shellapi.h>
#include <map>
#include <deque>
#include <fstream>
#include <chrono>
#include <cstdio>
#include <thread>
#include <mutex>

namespace xv::automation {
using recording::AutoMode;
using recording::Schedule;
using Clock = std::chrono::steady_clock;
inline const char* tr(const char* en,const char* es) { return i18n::spanish?es:en; }
struct Preferences {
    int splitMinutes=0, diskGiB=0;
    int continuousMinutes=nvr::defaultMinutes,continuousReserve=nvr::defaultReserve;
    bool connectionAlerts=false,recordingAlerts=false;
    std::map<std::string,Schedule> schedules;
};
struct Runtime {
    recording::Ownership ownership;
    uint64_t eventId=0;
    bool continuousOwned=false;int continuousMinutes=0;std::filesystem::path continuousDirectory;
    StreamWorker* worker=nullptr;
    bool wasLive=false, notifiedOffline=false;
    bool manualPause=false;
    recording::RecordingWatch watch;
    Clock::time_point offlineSince{};
};
struct DiskProbe {
    std::mutex mutex;
    bool busy=false, ready=false, valid=false;
    uint64_t free=0;
    std::filesystem::path path;
};
struct State {
    Preferences prefs,draft;
    std::map<std::string,Runtime> runtime;
    std::string account;
    bool loaded=false, open=false, low=false, diskKnown=false;
    bool diskWarningSent=false,continuousPaused=false,continuousWarning=false;
    uint64_t free=0;
    std::filesystem::path diskPath;
    Clock::time_point lastTick{}, lastProbe{};
    std::shared_ptr<DiskProbe> probe=std::make_shared<DiskProbe>();
    std::deque<std::string> notices;
    unsigned unread=0;
    std::string error;
};
inline State& state() { static State s; return s; }
inline std::string key(const CameraConfig& c) { return c.did+"|"+(c.channel.empty()?"0":c.channel); }
inline std::filesystem::path file() { return AppConfig::directory()/L"recording-automation-r55.json"; }
inline void load(App& app) {
    auto& s=state();
    const auto account=app.config().account.userId;
    if(s.loaded && s.account==account) return;
    s=State{}; s.loaded=true; s.account=account;
    try {
        const auto target=file();
        std::ifstream in(std::filesystem::exists(target)?target:AppConfig::directory()/L"recording-automation.json",std::ios::binary);
        auto j=nlohmann::json::parse(in,nullptr,false);
        if(!j.is_object() || j.value("account",std::string{})!=account) return;
        s.prefs.splitMinutes=std::clamp(j.value("splitMinutes",0),0,1440);
        s.prefs.diskGiB=std::clamp(j.value("diskGiB",0),0,9999);
        s.prefs.connectionAlerts=j.value("connectionAlerts",false);
        s.prefs.recordingAlerts=j.value("recordingAlerts",false);
        s.prefs.continuousMinutes=nvr::minutes(j.value("continuousMinutes",nvr::defaultMinutes));
        s.prefs.continuousReserve=nvr::reserve(j.value("continuousReserve",nvr::defaultReserve));
        if(j.contains("cameras") && j["cameras"].is_object()) {
            for(auto& [id,v]:j["cameras"].items()) {
                if(!v.is_object()) continue;
                Schedule x;
                x.mode=static_cast<AutoMode>(std::clamp(v.value("mode",0),0,3));
                x.days=std::clamp(v.value("days",127),0,127);
                x.start=std::clamp(v.value("start",0),0,1439);
                x.end=std::clamp(v.value("end",0),0,1439);
                s.prefs.schedules.emplace(id,x);
            }
        }
    } catch(...) { s.prefs=Preferences{}; }
}
inline bool save(const Preferences& p,const std::string& account) {
    try {
        auto j=nlohmann::json{{"account",account},{"splitMinutes",p.splitMinutes},
            {"diskGiB",p.diskGiB},{"continuousMinutes",p.continuousMinutes},{"continuousReserve",p.continuousReserve},{"connectionAlerts",p.connectionAlerts},{"recordingAlerts",p.recordingAlerts},{"cameras",nlohmann::json::object()}};
        for(auto& [id,x]:p.schedules)
            j["cameras"][id]={{"mode",static_cast<int>(x.mode)},{"days",x.days},{"start",x.start},{"end",x.end}};
        auto path=file(), tmp=path; tmp+=L".tmp";
        std::filesystem::create_directories(path.parent_path());
        { std::ofstream out(tmp,std::ios::binary|std::ios::trunc); out<<j.dump(2); out.close(); if(!out) return false; }
        return MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
    } catch(...) { return false; }
}
inline void notify(App& app, const std::string& msg) {
    auto& s=state();
    SYSTEMTIME t{}; GetLocalTime(&t);
    char stamp[24]{}; std::snprintf(stamp,sizeof(stamp),"%02u:%02u:%02u ",t.wHour,t.wMinute,t.wSecond);
    s.notices.push_front(std::string(stamp)+msg);
    if(s.notices.size()>80) s.notices.pop_back();
    ++s.unread;
    // The existing icon is present when the application is hidden in the tray.
    NOTIFYICONDATAW n{}; n.cbSize=sizeof(n); n.hWnd=app.windowHandle(); n.uID=17;
    n.uFlags=NIF_INFO; n.dwInfoFlags=NIIF_INFO;
    std::wstring wide;
    int count=MultiByteToWideChar(CP_UTF8,0,msg.data(),static_cast<int>(msg.size()),nullptr,0);
    if(count>0){wide.resize(count); MultiByteToWideChar(CP_UTF8,0,msg.data(),static_cast<int>(msg.size()),wide.data(),count);}
    wcsncpy_s(n.szInfo,wide.c_str(),_TRUNCATE);
    wcsncpy_s(n.szInfoTitle,L"Xiaomi Viewer Dual ES",_TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY,&n);
}
inline void diskTick(App& app,Clock::time_point now) {
    auto& s=state();
    const bool continuous=std::any_of(s.prefs.schedules.begin(),s.prefs.schedules.end(),[](const auto& pair){return pair.second.mode==AutoMode::Continuous;});
    if(s.prefs.diskGiB==0&&!continuous) {s.low=false;s.diskKnown=false;s.diskWarningSent=false;s.continuousPaused=false;s.continuousWarning=false;return;}
    const auto target=app.config().recordingsDirectory();
    if(target!=s.diskPath){s.diskPath=target;s.diskKnown=false;s.low=false;s.lastProbe={};s.diskWarningSent=false;s.continuousPaused=false;s.continuousWarning=false;}
    auto job=s.probe;
    {
        std::scoped_lock lock(job->mutex);
        if(job->ready) {
            if(job->path==target) {s.diskKnown=job->valid;s.free=job->free;}
            job->ready=false;
        }
        if(!job->busy && now-s.lastProbe>=std::chrono::seconds(continuous?5:15)) {
            s.lastProbe=now; job->busy=true;
            std::thread([job,target]{
                ULARGE_INTEGER available{}; bool valid=false;
                auto p=target;
                while(!p.empty()) {
                    if(GetDiskFreeSpaceExW(p.c_str(),&available,nullptr,nullptr)){valid=true;break;}
                    const auto e=GetLastError();
                    if(e!=ERROR_PATH_NOT_FOUND && e!=ERROR_FILE_NOT_FOUND) break;
                    auto parent=p.parent_path(); if(parent==p) break; p=parent;
                }
                std::scoped_lock lock(job->mutex);
                job->path=target; job->valid=valid; job->free=available.QuadPart;
                job->ready=true;job->busy=false;
            }).detach();
        }
    }
    s.low=s.diskKnown && recording::lowDisk(s.prefs.diskGiB,s.free);
    if(s.low&&!s.diskWarningSent) {
        notify(app,tr("Low recording disk space","Poco espacio libre para grabaciones"));
        s.diskWarningSent=true;
    }
    if(!s.low) s.diskWarningSent=false;
    const bool before=s.continuousPaused;
    s.continuousPaused=continuous&&(!nvr::spaceOkay(s.diskKnown,s.free,std::max(s.prefs.continuousReserve,s.prefs.diskGiB),before));
    if(s.continuousPaused&&s.diskKnown&&!s.continuousWarning){
        notify(app,tr("Continuous recording paused: free space reserve","Grabación continua pausada: reserva de espacio libre"));
        s.continuousWarning=true;
    }
    if(!s.continuousPaused)s.continuousWarning=false;
}
inline void manual(App& app,CameraStream& stream) {
    if(!app.signedIn()) return;
    load(app); auto& rt=state().runtime[key(stream.config)];rt.ownership.manual();rt.eventId=0;rt.continuousOwned=false;
    rt.manualPause=true;rt.watch={};
}
inline void tick(App& app) {
    if(!app.signedIn()) { motionEvents::resetSignedOut(); recording::segmentLimitMs.store(0);state().loaded=false;return; }
    load(app); auto& s=state();
    const auto now=Clock::now();
    if(now-s.lastTick<std::chrono::seconds(1))return;
    s.lastTick=now;
    recording::segmentLimitMs.store(int64_t(s.prefs.splitMinutes)*60000);
    diskTick(app,now);
    motionEvents::tick(app,!s.low&&(s.prefs.diskGiB==0||s.diskKnown));
    SYSTEMTIME t{};GetLocalTime(&t);
    const int day=(int(t.wDayOfWeek)+6)%7, minute=t.wHour*60+t.wMinute;
    const bool paused=app.cameraDiagnostics().busy() || (app.screen()==Screen::Playback&&!app.nvrPlaybackKeepsLive());
    for(auto& ptr:app.streams()) {
        auto& stream=*ptr;
        auto& rt=s.runtime[key(stream.config)];
        const auto it=s.prefs.schedules.find(key(stream.config));
        const Schedule schedule=it==s.prefs.schedules.end()?Schedule{}:it->second;
        const bool scheduled=recording::wanted(schedule,day,minute);
        const bool continuous=schedule.mode==AutoMode::Continuous;
        const auto event=motionEvents::activeEvent(stream);
        const bool desired=scheduled||event!=0;
        if(!scheduled)rt.manualPause=false;
        const auto recStatus=stream.worker?stream.worker->status():StreamWorker::Status{};
        const bool expect=s.prefs.recordingAlerts&&scheduled&&stream.config.enabled&&!rt.manualPause&&!paused&&!stream.pausedForSd&&!app.globallyRecording(stream);
        const auto notice=rt.watch.observe(expect,recStatus.recording,recStatus.recordingPath,recStatus.recordedBytes,recStatus.recordedMs,GetTickCount64());
        if(notice==recording::WatchNotice::Stopped)notify(app,stream.config.label()+tr(": automatic recording has not progressed for 45 s",": grabación automática sin avanzar durante 45 s"));
        if(notice==recording::WatchNotice::Resumed)notify(app,stream.config.label()+tr(": recording resumed",": grabación reanudada"));
        if(rt.worker!=stream.worker.get()) {
            rt.worker=stream.worker.get();
            rt.ownership.owned=false;rt.eventId=0;rt.continuousOwned=false;
        }
        if(!stream.worker || !stream.worker->running() || !stream.config.enabled || stream.pausedForSd || paused) {
            if(!stream.worker || !stream.worker->running()) {rt.worker=nullptr;rt.ownership.owned=false;rt.eventId=0;rt.continuousOwned=false;}
            rt.wasLive=false;rt.notifiedOffline=false;rt.offlineSince={};
            if(rt.continuousOwned&&stream.worker){stream.worker->stopRecording();rt.ownership.owned=false;rt.continuousOwned=false;}
            if(!desired) {if(rt.ownership.owned && stream.worker)stream.worker->stopRecording();rt.ownership.outside();rt.eventId=0;rt.continuousOwned=false;}
            continue;
        }
        const auto& st=recStatus;
        const bool live=st.state==StreamState::Streaming;
        if(!s.prefs.connectionAlerts) {rt.wasLive=false;rt.notifiedOffline=false;rt.offlineSince={};}
        else if(live) {
            if(rt.notifiedOffline)notify(app,stream.config.label()+tr(" reconnected"," reconectada"));
            rt.wasLive=true;rt.notifiedOffline=false;rt.offlineSince={};
        } else if(rt.wasLive) {
            if(rt.offlineSince==Clock::time_point{})rt.offlineSince=now;
            if(!rt.notifiedOffline && now-rt.offlineSince>=std::chrono::seconds(10)){
                notify(app,stream.config.label()+tr(" disconnected"," desconectada"));
                rt.notifiedOffline=true;
            }
        }
        if(!desired) {
            if(rt.ownership.owned)stream.worker->stopRecording();
            rt.ownership.outside();rt.eventId=0;rt.continuousOwned=false;continue;
        }
        if(app.globallyRecording(stream)) {
            if(event)motionEvents::covered(stream,app.globalRecordingFile(stream));
            if(rt.ownership.owned)stream.worker->stopRecording();
            rt.ownership.owned=false;rt.eventId=0;rt.continuousOwned=false;continue;
        }
        const auto continuousDir=continuous?nvr::lensDirectory(app.config().recordingsDirectory(),s.account,key(stream.config),stream.config.label()):std::filesystem::path{};
        if(rt.ownership.owned&&
            ((rt.continuousOwned!=continuous)||
             (rt.continuousOwned&&(s.continuousPaused||rt.continuousDirectory!=continuousDir||rt.continuousMinutes!=s.prefs.continuousMinutes)))){
            stream.worker->stopRecording();rt.ownership.owned=false;rt.eventId=0;rt.continuousOwned=false;continue;
        }
        if(rt.ownership.owned) {
            if(rt.eventId&&rt.eventId!=event) {
                stream.worker->stopRecording();rt.ownership.owned=false;rt.eventId=0;rt.continuousOwned=false;continue;
            }
            if(event&&!rt.eventId)motionEvents::covered(stream,st.recordingFullPath);
            if(!stream.worker->recordingRequested()) {
                rt.ownership.manual();rt.eventId=0;rt.continuousOwned=false;
                if(!st.recordingError.empty())notify(app,stream.config.label()+tr(": recording stopped with an error",": grabación detenida por un error"));
            }
            continue;
        }
        if(event&&stream.worker->recordingRequested())motionEvents::covered(stream,st.recordingFullPath);
        if(rt.ownership.suppressed || !live || s.low || (continuous&&s.continuousPaused) || (s.prefs.diskGiB>0&&!s.diskKnown) ||
            stream.worker->recordingRequested())continue;
        if(st.protocol=="cs2-relay"&&!recording::canStartRemoteRecording(live,stream.config.remoteAudio,!st.audio.empty()))continue;
        if(continuous){
            stream.worker->startContinuousRecording(continuousDir,s.prefs.continuousMinutes);
            rt.eventId=0;rt.continuousOwned=true;
            rt.continuousMinutes=s.prefs.continuousMinutes;rt.continuousDirectory=continuousDir;
        }else if(!scheduled&&event) {
            stream.worker->startEventRecording(motionEvents::eventDirectory(app,stream,event),event);
            rt.eventId=event;
        }else{
            stream.worker->startRecording(app.config().recordingsDirectory());rt.eventId=0;
        }
        rt.ownership.owned=true;
    }
}
inline void request(App& app) {
    load(app);auto& s=state();s.draft=s.prefs;s.open=true;s.error.clear();
}
inline void status(App& app) {
    if(!app.signedIn())return;
    auto& s=state();
    if(s.low || s.continuousPaused || s.unread) {
        ImGui::SameLine();
        if(ImGui::SmallButton((s.low||s.continuousPaused)?tr("LOW DISK / NVR","POCO DISCO / NVR"):tr("Alerts","Avisos")))request(app);
    }
}
inline void draw(App& app) {
    auto& s=state();
    if(!app.signedIn())return;
    if(s.open){ImGui::OpenPopup("##RecordingAutomation");s.open=false;}
    ImGui::SetNextWindowSize(ImVec2(760,710),ImGuiCond_FirstUseEver);
    if(!ImGui::BeginPopupModal("##RecordingAutomation",nullptr,ImGuiWindowFlags_NoSavedSettings))return;
    ImGui::TextUnformatted(tr("Automatic recording and alerts","Grabación automática y avisos"));
    auto& p=s.draft;
    ImGui::TextWrapped("%s",tr("Choose a mode for each enabled view. Startup records until manually stopped. Schedules use Windows local time.","Elige un modo por vista. Al iniciar graba hasta detener manualmente. Los horarios usan la hora local de Windows."));
    ImGui::Separator();
    ImGui::InputInt(tr("Split files (minutes; 0 = off)","Dividir archivos (minutos; 0 = no)"),&p.splitMinutes);
    p.splitMinutes=std::clamp(p.splitMinutes,0,1440);
    ImGui::TextWrapped("%s",tr("At the next suitable keyframe. Individual and separate group files only.","En el siguiente fotograma clave válido. Solo archivos individuales o grupo separado."));
    ImGui::InputInt(tr("Low free space (GiB; 0 = off)","Espacio libre mínimo (GiB; 0 = no)"),&p.diskGiB);
    p.diskGiB=std::clamp(p.diskGiB,0,9999);
    ImGui::TextWrapped("%s",tr("Warn and prevent new automatic starts; never delete files or stop ongoing recordings.","Avisa e impide nuevos inicios automáticos; nunca borra archivos ni detiene grabaciones en curso."));
    if(s.diskKnown)ImGui::Text("%s: %.1f GiB",tr("Free","Libre"),double(s.free)/(1024*1024*1024));
    else if(s.prefs.diskGiB>0)ImGui::TextUnformatted(tr("Checking free space...","Consultando espacio libre..."));
    ImGui::Separator();
    ImGui::TextUnformatted(tr("Continuous recording (24/7)","Grabación continua (24/7)"));
    ImGui::InputInt(tr("NVR segment (minutes)","Segmentos NVR (minutos)"),&p.continuousMinutes);
    p.continuousMinutes=nvr::minutes(p.continuousMinutes);
    ImGui::InputInt(tr("NVR free-space reserve (GiB)","Reserva NVR de espacio libre (GiB)"),&p.continuousReserve);
    p.continuousReserve=nvr::reserve(p.continuousReserve);
    ImGui::TextWrapped("%s",tr("Only continuous mode pauses at this reserve; resumes with 1 GiB extra. No automatic deletion. Files: Continuous Recordings / camera / date / hour.",
        "Solo el modo continuo se pausa al alcanzar la reserva; reanuda con 1 GiB adicional. Sin borrado automático. Archivos: Continuous Recordings / cámara / fecha / hora."));
    if(s.continuousPaused)ImGui::TextColored(ImVec4(1,.6f,.2f,1),"%s",tr("NVR waiting for disk space","NVR esperando espacio libre"));
    ImGui::Checkbox(tr("Disconnect/reconnect alerts","Avisos de desconexión y reconexión"),&p.connectionAlerts);
    ImGui::Checkbox(tr("Automatic recording stopped/resumed alerts","Avisos de grabación automática detenida / reanudada"),&p.recordingAlerts);
    ImGui::Separator();
    if(ImGui::SmallButton(tr("All enabled: startup","Todas activas: al iniciar"))){
        for(auto& c:app.config().cameras)if(c.enabled)p.schedules[key(c)].mode=AutoMode::Startup;
    }
    ImGui::SameLine();
    if(ImGui::SmallButton(tr("All enabled: continuous","Todas activas: continua"))){
        for(auto& c:app.config().cameras)if(c.enabled)p.schedules[key(c)].mode=AutoMode::Continuous;
    }
    ImGui::SameLine();
    if(ImGui::SmallButton(tr("All: manual","Todas: manual")))for(auto& [id,x]:p.schedules)x.mode=AutoMode::Manual;
    if(ImGui::BeginChild("##schedules",ImVec2(0,200),true)){
        for(auto& c:app.config().cameras){
            auto& x=p.schedules[key(c)]; ImGui::PushID(key(c).c_str());
            ImGui::TextUnformatted(c.label().c_str());if(!c.enabled){ImGui::SameLine();ImGui::TextDisabled("%s",tr("disabled","desactivada"));}
            int m=int(x.mode);const char* modes[]={tr("Manual","Manual"),tr("At startup","Al iniciar"),tr("Schedule","Horario"),tr("Continuous 24/7","Continua 24/7")};
            ImGui::SetNextItemWidth(190);if(ImGui::Combo("##mode",&m,modes,4))x.mode=static_cast<AutoMode>(m);
            if(x.mode==AutoMode::Schedule){
                const char* en[]={"Mo","Tu","We","Th","Fr","Sa","Su"};const char* es[]={"Lu","Ma","Mi","Ju","Vi","Sa","Do"};
                for(int d=0;d<7;++d){ImGui::SameLine();bool v=(x.days&(1<<d))!=0;if(ImGui::Checkbox(i18n::spanish?es[d]:en[d],&v)){if(v)x.days|=1<<d;else x.days&=~(1<<d);}}
                int start[]={x.start/60,x.start%60},end[]={x.end/60,x.end%60};
                ImGui::SetNextItemWidth(150);if(ImGui::InputInt2(tr("From (h,m)","Desde (h,m)"),start))x.start=60*std::clamp(start[0],0,23)+std::clamp(start[1],0,59);
                ImGui::SameLine();ImGui::SetNextItemWidth(150);if(ImGui::InputInt2(tr("To (h,m)","Hasta (h,m)"),end))x.end=60*std::clamp(end[0],0,23)+std::clamp(end[1],0,59);
            }
            ImGui::Separator();ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::TextWrapped("%s",tr("Overnight schedules continue into the following day. Equal times mean 24 hours.","Los horarios nocturnos continúan al día siguiente. Horas iguales: 24 horas."));
    ImGui::TextUnformatted(tr("Recent alerts","Últimos avisos"));
    if(ImGui::BeginChild("##alerts",ImVec2(0,82),true)){
        for(const auto& message:s.notices)ImGui::TextWrapped("%s",message.c_str());
        if(s.notices.empty())ImGui::TextDisabled("%s",tr("No alerts","Sin avisos"));
    }ImGui::EndChild();
    s.unread=0;
    if(!s.error.empty())ImGui::TextWrapped("%s",s.error.c_str());
    if(ImGui::Button(tr("Save","Guardar"))) {
        if(save(p,s.account)) {
            // Changing the mode/interval explicitly permits a new automatic start.
            for(auto& [id,rt]:s.runtime){
                auto before=s.prefs.schedules.find(id),after=p.schedules.find(id);
                if(after!=p.schedules.end() && (before==s.prefs.schedules.end() ||
                    before->second.mode!=after->second.mode || before->second.days!=after->second.days ||
                    before->second.start!=after->second.start || before->second.end!=after->second.end))
                    {rt.ownership.suppressed=false;rt.manualPause=false;rt.watch={};}
            }
            s.prefs=p;s.lastTick={};s.lastProbe={};ImGui::CloseCurrentPopup();
        }else s.error=tr("Could not save preferences","No se pudieron guardar las preferencias");
    }
    ImGui::SameLine();if(ImGui::Button(tr("Cancel","Cancelar")))ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
}
