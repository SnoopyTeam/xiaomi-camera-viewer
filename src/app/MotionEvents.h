#pragma once
#include "app/App.h"
#include "media/MotionPolicy.h"
#include "media/AutomationPolicy.h"
#include "media/EventRetention.h"
#include "render/Snapshot.h"
#include "ui/Locale.h"
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <shellapi.h>
#include <map>
#include <deque>
#include <fstream>
#include <future>
#include <format>
#include <array>

namespace xv::motionEvents {
inline const char* tr(const char* en,const char* es){return i18n::spanish?es:en;}
inline std::string key(const CameraConfig& c){return c.did+"|"+(c.channel.empty()?"0":c.channel);}
struct Pref {
    bool enabled=false,record=false,capture=false,alert=false;
    int sensitivity=50,hold=30,preSeconds=0;
    bool scheduled=false;
    int days=127,start=0,end=0;
    uint64_t zones=motion::allZones;
};
struct Event {
    uint64_t id=0;
    std::string camera,label,time,capture;
    int score=0;
    bool record=false;
    std::vector<std::string> clips;
    bool covered=false;
};
struct Runtime {
    StreamWorker* worker=nullptr;
    motion::EventLatch latch;
    Pref previous{};
    bool changed=false;
    uint64_t eventId=0;
};
struct Pending {
    uint64_t id=0,deadline=0;
    std::string camera;
    snapshot::Stamp stamp;
};
struct CaptureTask {
    std::string account;
    uint64_t id=0;
    std::future<snapshot::Result> future;
};
struct State {
    std::string account,selected,filter,error;
    char date[16]{};
    bool loaded=false,open=false,dirty=false,historyTab=false;
    unsigned unread=0;
    uint64_t nextId=0;
    std::map<std::string,Pref> prefs,draft;
    std::map<std::string,Runtime> runtime;
    std::deque<Event> history;
    std::deque<Pending> captures;
    int retentionDays=0,draftDays=0;
    bool confirmRetention=false;
    uint64_t lastCleanup=0;
    size_t removed=0;
    std::vector<eventRecording::Identity> catalog;
};
inline State& state(){static State s;return s;}
inline std::vector<CaptureTask>& tasks(){static std::vector<CaptureTask> t;return t;}
inline std::filesystem::path file(const std::string& account,bool old=false){
    // Separate account-local files; no credentials, tokens or IPs.
    uint64_t hash=14695981039346656037ull;
    for(unsigned char c:account){hash^=c;hash*=1099511628211ull;}
    return AppConfig::directory()/std::filesystem::path(std::format(L"{}{:016x}.json",old?L"motion-events-":L"motion-events-r54-",hash));
}
inline Pref parsePref(const nlohmann::json& j){
    Pref p;
    p.enabled=j.value("enabled",false);p.record=j.value("record",false);
    p.capture=j.value("capture",false);p.alert=j.value("alert",false);
    p.sensitivity=std::clamp(j.value("sensitivity",50),1,100);
    p.hold=std::clamp(j.value("hold",30),5,300);
    p.preSeconds=std::clamp(j.value("preSeconds",0),0,eventRecording::maxSeconds);
    p.scheduled=j.value("scheduled",false);p.days=std::clamp(j.value("days",127),0,127);
    p.start=std::clamp(j.value("start",0),0,1439);p.end=std::clamp(j.value("end",0),0,1439);
    p.zones=j.value("zones",motion::allZones)&motion::allZones;
    return p;
}
inline void load(App& app){
    auto& s=state();const auto account=app.config().account.userId;
    if(s.loaded&&s.account==account)return;
    s=State{};s.account=account;s.loaded=true;
    try{
        const auto current=file(account);
        const auto source=std::filesystem::exists(current)?current:file(account,true);
        std::ifstream in(source,std::ios::binary);
        auto j=nlohmann::json::parse(in,nullptr,false);
        if(!j.is_object()||j.value("account",std::string{})!=account)return;
        s.retentionDays=std::clamp(j.value("retentionDays",0),0,3650);
        if(j.contains("catalog")&&j["catalog"].is_array())for(auto& entry:j["catalog"]){
            try{
                if(s.catalog.size()>=50000)break;
                auto path=std::filesystem::u8path(entry.value("path",std::string{}));
                if(path.empty())continue;
                s.catalog.push_back({path,entry.value("size",uint64_t{0}),entry.value("modified",uint64_t{0}),
                    entry.value("index",uint64_t{0}),entry.value("volume",uint32_t{0})});
            }catch(...){}
        }
        if(j.contains("cameras")&&j["cameras"].is_object()){
            for(auto& [id,data]:j["cameras"].items())if(data.is_object()){
                try{s.prefs.emplace(id,parsePref(data));}catch(...){}
            }
        }
        if(j.contains("events")&&j["events"].is_array())for(auto& data:j["events"]){
            try{
                Event e{data.value("id",uint64_t{0}),data.value("camera",std::string{}),
                    data.value("label",std::string{}),data.value("time",std::string{}),
                    data.value("capture",std::string{}),data.value("score",0),data.value("record",false)};
                if(!e.id||e.camera.empty())continue;
                e.covered=data.value("covered",false);
                if(data.contains("clips")&&data["clips"].is_array())for(auto& clip:data["clips"]){
                    if(clip.is_string()&&e.clips.size()<64)e.clips.push_back(clip.get<std::string>());
                }
                if(e.capture=="pending")e.capture="interrupted";
                s.nextId=std::max(s.nextId,e.id);s.history.push_back(std::move(e));
                if(s.history.size()>=1000)break;
            }catch(...){}
        }
    }catch(...){s.prefs.clear();s.history.clear();}
}
inline bool save(){
    auto& s=state();
    try{
        nlohmann::json j={{"account",s.account},{"cameras",nlohmann::json::object()},{"events",nlohmann::json::array()}};
        j["retentionDays"]=s.retentionDays;j["catalog"]=nlohmann::json::array();
        for(const auto& item:s.catalog){auto bytes=item.path.u8string();j["catalog"].push_back({{"path",std::string(bytes.begin(),bytes.end())},{"size",item.size},{"modified",item.modified},{"index",item.index},{"volume",item.volume}});}
        for(auto& [id,p]:s.prefs)j["cameras"][id]={{"enabled",p.enabled},{"record",p.record},{"capture",p.capture},
            {"alert",p.alert},{"hold",p.hold},{"sensitivity",p.sensitivity},{"zones",p.zones},{"preSeconds",p.preSeconds},
            {"scheduled",p.scheduled},{"days",p.days},{"start",p.start},{"end",p.end}};
        for(auto& e:s.history)j["events"].push_back({{"id",e.id},{"camera",e.camera},{"label",e.label},
            {"time",e.time},{"score",e.score},{"record",e.record},{"capture",e.capture},{"clips",e.clips},{"covered",e.covered}});
        auto path=file(s.account),tmp=path;tmp+=L".tmp";
        std::filesystem::create_directories(path.parent_path());
        {std::ofstream out(tmp,std::ios::binary|std::ios::trunc);out<<j.dump(2);out.close();if(!out)return false;}
        if(!MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))return false;
        s.dirty=false;return true;
    }catch(...){return false;}
}
inline void updateCapture(uint64_t id,std::string result){
    auto& s=state();for(auto& e:s.history)if(e.id==id){e.capture=std::move(result);s.dirty=true;break;}
}
inline void notify(App& app,const std::string& name){
    ++state().unread;
    const auto text=std::string(tr("Motion detected: ","Movimiento detectado: "))+name;
    std::wstring wide;
    int n=MultiByteToWideChar(CP_UTF8,0,text.data(),int(text.size()),nullptr,0);
    if(n>0){wide.resize(n);MultiByteToWideChar(CP_UTF8,0,text.data(),int(text.size()),wide.data(),n);}
    NOTIFYICONDATAW icon{};icon.cbSize=sizeof(icon);icon.hWnd=app.windowHandle();icon.uID=17;
    icon.uFlags=NIF_INFO;icon.dwInfoFlags=NIIF_INFO;
    wcsncpy_s(icon.szInfo,wide.c_str(),_TRUNCATE);wcsncpy_s(icon.szInfoTitle,L"Xiaomi Viewer Dual ES",_TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY,&icon);
}
inline std::string utf8(const std::filesystem::path& path){const auto v=path.u8string();return {v.begin(),v.end()};}
inline Event* findEvent(uint64_t id){
    for(auto& e:state().history)if(e.id==id)return &e;return nullptr;
}
inline void linkClip(uint64_t event,const std::filesystem::path& path,bool covered=false){
    if(auto* e=findEvent(event)){
        auto value=utf8(path);
        if(covered&&!e->covered){e->covered=true;state().dirty=true;}
        if(!value.empty()&&e->clips.size()<64&&std::find(e->clips.begin(),e->clips.end(),value)==e->clips.end()){
            e->clips.push_back(std::move(value));state().dirty=true;
        }
    }
}
inline void flushCompletions(App& app){
    if(!app.signedIn())return;
    load(app);auto& s=state();
    for(auto& clip:eventRecording::take(s.account)){
        linkClip(clip.event,clip.path);
        // Only catalog files produced by this app and actually finalized.
        // File identity is captured once; changed/replaced files can never be purged.
        if(s.catalog.size()<50000){
            if(auto identity=eventRecording::identify(clip.path)){
                if(std::none_of(s.catalog.begin(),s.catalog.end(),[&](const auto& item){return item.path==identity->path&&eventRecording::same(item,*identity);})){
                    s.catalog.push_back(std::move(*identity));s.dirty=true;
                }
            }
        }
    }
    if(s.dirty&&!save())s.error=tr("Could not save event history","No se pudo guardar el historial");
}
inline std::filesystem::path eventDirectory(App& app,const CameraStream& stream,uint64_t event){
    std::string name=stream.config.label();
    for(char& c:name)if(static_cast<unsigned char>(c)<32||std::string_view("<>:\"/\\|?*").find(c)!=std::string_view::npos)c='-';
    if(name.size()>80){size_t n=80;while(n>0&&(static_cast<unsigned char>(name[n])&0xc0)==0x80)--n;name.resize(n);}
    while(!name.empty()&&(name.back()=='.'||name.back()==' '))name.pop_back();
    uint64_t hash=14695981039346656037ull;
    for(unsigned char c:key(stream.config)){hash^=c;hash*=1099511628211ull;}
    const auto* entry=findEvent(event);
    const auto t=snapshot::now().local;
    const auto date=entry&&entry->time.size()>=10?entry->time.substr(0,10):std::format("{:04}-{:02}-{:02}",t.wYear,t.wMonth,t.wDay);
    return eventRecording::root(app.config().recordingsDirectory())/
        std::filesystem::u8path(std::format("{:016x} - {}",hash,name))/std::filesystem::u8path(date);
}
inline uint64_t activeEvent(const CameraStream& stream){
    const auto& s=state();const auto id=key(stream.config);
    const auto p=s.prefs.find(id);const auto r=s.runtime.find(id);
    return p!=s.prefs.end()&&r!=s.runtime.end()&&p->second.enabled&&p->second.record&&r->second.latch.active?r->second.eventId:0;
}
inline void covered(const CameraStream& stream,const std::filesystem::path& path){
    if(auto event=activeEvent(stream))linkClip(event,path,true);
}
struct CleanupTask {
    std::string account;
    std::shared_ptr<std::atomic_bool> cancelled;
    std::future<std::vector<eventRecording::Identity>> future;
};
inline CleanupTask& cleanupTask(){static CleanupTask task;return task;}
inline void cancelCleanup(){auto& t=cleanupTask();if(t.cancelled)t.cancelled->store(true);}
inline void retentionTick(App& app,uint64_t now){
    auto& s=state();auto& job=cleanupTask();
    if(job.future.valid()){
        if(job.future.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try{
            auto deleted=job.future.get();
            if(s.account==job.account)for(const auto& item:deleted){
                s.catalog.erase(std::remove_if(s.catalog.begin(),s.catalog.end(),[&](const auto& x){return x.path==item.path&&eventRecording::same(x,item);}),s.catalog.end());
                ++s.removed;s.dirty=true;
            }
        }catch(...){}
    }
    if(s.retentionDays<=0||app.screen()==Screen::Playback||app.cameraDiagnostics().busy()||
        (s.lastCleanup&&now-s.lastCleanup<3600000))return;
    s.lastCleanup=now;const auto utc=eventRecording::utcNow();
    std::vector<eventRecording::Identity> candidates;
    for(const auto& item:s.catalog){
        if(eventRecording::olderThan(item.modified,utc,s.retentionDays)&&
           eventRecording::eligiblePath(app.config().recordingsDirectory(),item.path))candidates.push_back(item);
        if(candidates.size()>=50)break;
    }
    if(candidates.empty())return;
    const auto base=app.config().recordingsDirectory();const auto days=s.retentionDays;
    job.account=s.account;job.cancelled=std::make_shared<std::atomic_bool>(false);
    auto cancel=job.cancelled;
    try{
        job.future=std::async(std::launch::async,[base,days,utc,cancel,candidates=std::move(candidates)]{
            std::vector<eventRecording::Identity> deleted;
            for(const auto& item:candidates){
                if(cancel->load())break;
                if(eventRecording::retire(base,item,days,utc)==eventRecording::DeleteResult::Deleted)deleted.push_back(item);
            }
            return deleted;
        });
    }catch(...){}
}
inline bool armed(const Pref& p,const SYSTEMTIME& t){
    return p.enabled&&(!p.scheduled||recording::within({recording::AutoMode::Schedule,p.days,p.start,p.end},
        (int(t.wDayOfWeek)+6)%7,t.wHour*60+t.wMinute));
}
inline CameraStream* streamFor(App& app,const std::string& id){
    for(auto& stream:app.streams())if(key(stream->config)==id)return stream.get();
    return nullptr;
}
inline void pollCaptures(App& app,uint64_t now,bool spaceOkay){
    auto& s=state();auto& work=tasks();
    for(auto it=work.begin();it!=work.end();){
        if(it->future.wait_for(std::chrono::seconds(0))!=std::future_status::ready){++it;continue;}
        try{
            auto result=it->future.get();
            if(it->account==s.account)updateCapture(it->id,result.ok()?utf8(result.path):"failed");
        }catch(...){if(it->account==s.account)updateCapture(it->id,"failed");}
        it=work.erase(it);
    }
    for(auto it=s.captures.begin();it!=s.captures.end();){
        if(!spaceOkay){updateCapture(it->id,"low-space");it=s.captures.erase(it);continue;}
        if(now>=it->deadline){updateCapture(it->id,"unavailable");it=s.captures.erase(it);continue;}
        if(work.size()>=2)break;
        auto* stream=streamFor(app,it->camera);
        if(!stream||!stream->worker||stream->pausedForSd||
           stream->worker->status().state!=StreamState::Streaming){++it;continue;}
        auto& surface=stream->texture;
        // Only a freshly decoded image is accepted. No second camera connection.
        if(!stream->worker->present(app.gpu(),surface)||!surface.ready()){++it;continue;}
        snapshot::Frame frame;std::string error;bool ok=false;
        try{
            D3D11Context::ContextLock lock(app.gpu());
            ok=snapshot::readback(app.gpu().device(),app.gpu().context(),surface.view(),frame,error);
        }catch(...){}
        if(!ok){updateCapture(it->id,"failed");it=s.captures.erase(it);continue;}
        auto root=app.config().recordingsDirectory()/L"Motion Events";
        const auto label=stream->config.label();
        const auto stamp=it->stamp;
        try{
            work.push_back({s.account,it->id,std::async(std::launch::async,
                [root,label,stamp,frame=std::move(frame)]{return snapshot::savePng(root,frame,label,stamp);})});
        }catch(...){updateCapture(it->id,"failed");}
        it=s.captures.erase(it);
    }
}
inline void resetSignedOut(){
    cancelCleanup();auto& s=state();s.loaded=false;s.open=false;s.runtime.clear();s.captures.clear();s.unread=0;
}
inline void tick(App& app,bool spaceOkay){
    if(!app.signedIn()){resetSignedOut();return;}
    load(app);auto& s=state();const uint64_t now=GetTickCount64();
    flushCompletions(app);retentionTick(app,now);SYSTEMTIME local{};GetLocalTime(&local);
    const bool paused=app.cameraDiagnostics().busy()||(app.screen()==Screen::Playback&&!app.nvrPlaybackKeepsLive());
    for(auto& ptr:app.streams()){
        auto& stream=*ptr;const auto id=key(stream.config);
        const auto found=s.prefs.find(id);const Pref p=found==s.prefs.end()?Pref{}:found->second;
        auto& rt=s.runtime[id];
        const bool available=stream.worker&&stream.worker->running()&&stream.config.enabled&&!stream.pausedForSd&&!paused&&
            stream.worker->status().state==StreamState::Streaming;
        const bool enabled=armed(p,local)&&available&&p.zones!=0;
        if(stream.worker){stream.worker->configureMotion(enabled,p.sensitivity,p.zones);
            stream.worker->configurePreroll(enabled&&p.record?p.preSeconds:0);}
        if(rt.worker!=stream.worker.get()||rt.previous.enabled!=p.enabled||rt.previous.zones!=p.zones||
            rt.previous.sensitivity!=p.sensitivity){
            rt.worker=stream.worker.get();rt.latch.reset();rt.changed=true;
        }
        rt.previous=p;
        if(!enabled){rt.latch.reset();rt.eventId=0;rt.changed=true;continue;}
        const auto obs=stream.worker->motionObservation();
        // Ignore an observation left over from an older config or stopped stream.
        if(rt.changed){rt.latch.lastSeen=obs.hit;rt.changed=false;continue;}
        const auto hit=obs.state==2?obs.hit:0;
        if(rt.latch.update(hit,now,uint64_t(p.hold)*1000)){
            const auto stamp=snapshot::now();const auto& t=stamp.local;
            Event e{++s.nextId,id,stream.config.label(),
                std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond),
                p.capture?(spaceOkay?"pending":"low-space"):"",obs.score,p.record};
            if(p.capture&&spaceOkay){
                if(s.captures.size()<12)s.captures.push_back({e.id,now+7000,id,stamp});
                else e.capture="unavailable";
            }
            rt.eventId=e.id;
            s.history.push_front(std::move(e));if(s.history.size()>1000)s.history.pop_back();
            s.dirty=true;if(p.alert)notify(app,stream.config.label());
        }
    }
    pollCaptures(app,now,spaceOkay);
    // Keep an on-disk bounded history; a failed write is retried on later ticks.
    if(s.dirty&&!save())s.error=tr("Could not save event history","No se pudo guardar el historial");
}
inline bool desired(const CameraStream& stream){return activeEvent(stream)!=0;}
inline void request(App& app,bool history=false){load(app);auto& s=state();s.draft=s.prefs;s.draftDays=s.retentionDays;s.confirmRetention=s.retentionDays>0;s.open=true;s.historyTab=history;s.error.clear();}
inline void status(App& app){
    if(!app.signedIn()||!state().unread)return;
    ImGui::SameLine();
    auto label=std::format("{} ({})",tr("Motion","Movimiento"),state().unread);
    if(ImGui::SmallButton(label.c_str()))request(app,true);
}
inline void zones(App& app,const std::string& id,Pref& p){
    const auto* stream=streamFor(app,id);
    const bool image=stream&&stream->texture.ready()&&stream->worker&&stream->worker->running()&&
        stream->worker->status().state==StreamState::Streaming&&!stream->pausedForSd;
    const float w=std::min(ImGui::GetContentRegionAvail().x,450.f);
    const float ratio=image&&stream->texture.width()?float(stream->texture.height())/stream->texture.width():9.f/16;
    const float h=std::clamp(w*ratio,100.f,240.f);
    const auto a=ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##motionzones",ImVec2(w,h));
    const auto b=ImVec2(a.x+w,a.y+h);
    auto* draw=ImGui::GetWindowDrawList();
    draw->AddRectFilled(a,b,IM_COL32(24,28,34,255));
    if(image)draw->AddImage(reinterpret_cast<ImTextureID>(stream->texture.view()),a,b);
    for(int y=0;y<motion::rows;++y)for(int x=0;x<motion::columns;++x){
        const auto bit=uint64_t{1}<<(y*motion::columns+x);
        auto tl=ImVec2(a.x+w*x/motion::columns,a.y+h*y/motion::rows);
        auto br=ImVec2(a.x+w*(x+1)/motion::columns,a.y+h*(y+1)/motion::rows);
        draw->AddRectFilled(tl,br,(p.zones&bit)?IM_COL32(20,155,90,75):IM_COL32(0,0,0,160));
        draw->AddRect(tl,br,IM_COL32(210,220,230,100));
    }
    if(ImGui::IsItemClicked()){
        const auto pos=ImGui::GetIO().MousePos;
        int x=std::clamp(int((pos.x-a.x)*motion::columns/w),0,motion::columns-1);
        int y=std::clamp(int((pos.y-a.y)*motion::rows/h),0,motion::rows-1);
        p.zones^=uint64_t{1}<<(y*motion::columns+x);
    }
    if(ImGui::SmallButton(tr("Select all","Seleccionar todo")))p.zones=motion::allZones;
    ImGui::SameLine();if(ImGui::SmallButton(tr("Clear zones","Vaciar zonas")))p.zones=0;
    ImGui::SameLine();ImGui::TextDisabled("%s",tr("Green = monitored area","Verde = zona vigilada"));
}
inline const char* captureLabel(const std::string& value){
    if(value.empty())return "-";
    if(value=="pending")return tr("Pending","Pendiente");
    if(value=="failed")return tr("Failed","Error");
    if(value=="unavailable"||value=="interrupted")return tr("Unavailable","No disponible");
    if(value=="low-space")return tr("Low space","Poco espacio");
    return tr("Saved","Guardada");
}
inline bool openCapture(App& app,const std::string& value){
    try{
        const auto candidate=std::filesystem::weakly_canonical(std::filesystem::u8path(value));
        const auto root=std::filesystem::weakly_canonical(app.config().recordingsDirectory()/L"Motion Events");
        auto relative=candidate.lexically_relative(root);
        if(relative.empty()||relative.is_absolute()||*relative.begin()==L".."||
           candidate.extension()!=L".png"||!std::filesystem::is_regular_file(candidate))return false;
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",candidate.c_str(),nullptr,nullptr,SW_SHOWNORMAL))>32;
    }catch(...){return false;}
}
inline std::filesystem::path validClip(App& app,const std::string& value){
    try{
        auto file=std::filesystem::weakly_canonical(std::filesystem::u8path(value));
        auto root=std::filesystem::weakly_canonical(app.config().recordingsDirectory());
        auto relative=file.lexically_relative(root);
        if(relative.empty()||relative.is_absolute()||*relative.begin()==L".."||file.extension()!=L".mkv"||
           !std::filesystem::is_regular_file(file))return {};
        return file;
    }catch(...){return {};}
}
inline void draw(App& app){
    auto& s=state();if(!app.signedIn())return;
    if(s.open){ImGui::OpenPopup("##MotionEvents");s.open=false;}
    ImGui::SetNextWindowSize(ImVec2(810,760),ImGuiCond_FirstUseEver);
    std::filesystem::path playPath;
    if(!ImGui::BeginPopupModal("##MotionEvents",nullptr,ImGuiWindowFlags_NoSavedSettings))return;
    ImGui::TextUnformatted(tr("Motion detection and events","Detección de movimiento y eventos"));
    if(ImGui::BeginTabBar("##MotionTabs")){
        if(ImGui::BeginTabItem(tr("Settings","Configuración"))){
            auto& cameras=app.config().cameras;
            if(!cameras.empty()){
                auto selected=std::find_if(cameras.begin(),cameras.end(),[&](const auto& c){return key(c)==s.selected;});
                if(selected==cameras.end()){selected=cameras.begin();s.selected=key(*selected);}
                if(ImGui::BeginCombo(tr("Camera","Cámara"),selected->label().c_str())){
                    for(auto& c:cameras){const auto id=key(c);ImGui::PushID(id.c_str());
                        if(ImGui::Selectable(c.label().c_str(),id==s.selected))s.selected=id;
                        ImGui::PopID();}
                    ImGui::EndCombo();
                }
                auto& p=s.draft[s.selected];
                ImGui::Checkbox(tr("Enable local motion detection","Activar detección local de movimiento"),&p.enabled);
                ImGui::Checkbox(tr("Record on motion","Grabar al detectar movimiento"),&p.record);
                ImGui::SameLine();ImGui::Checkbox(tr("Save event snapshot","Guardar captura del evento"),&p.capture);
                ImGui::SameLine();ImGui::Checkbox(tr("Notify","Avisar"),&p.alert);
                ImGui::SliderInt(tr("Sensitivity","Sensibilidad"),&p.sensitivity,1,100);
                ImGui::SliderInt(tr("Seconds after last motion","Segundos tras el último movimiento"),&p.hold,5,300);
                ImGui::SliderInt(tr("Pre-record seconds (0 = off)","Pregrabación segundos (0 = no)"),&p.preSeconds,0,eventRecording::maxSeconds);
                ImGui::SetItemTooltip("%s",tr("16 MiB per lens; actual duration depends on bitrate and keyframes.","16 MiB por lente; la duración real depende del bitrate y los fotogramas clave."));
                ImGui::Checkbox(tr("Arm only during schedule","Activar solo durante el horario"),&p.scheduled);
                if(p.scheduled){
                    const char* en[]={"Mo","Tu","We","Th","Fr","Sa","Su"};const char* es[]={"Lu","Ma","Mi","Ju","Vi","Sa","Do"};
                    for(int i=0;i<7;++i){if(i)ImGui::SameLine();bool v=(p.days&(1<<i))!=0;
                        if(ImGui::Checkbox(i18n::spanish?es[i]:en[i],&v)){if(v)p.days|=1<<i;else p.days&=~(1<<i);}}
                    int start[]={p.start/60,p.start%60},end[]={p.end/60,p.end%60};
                    ImGui::SetNextItemWidth(130);if(ImGui::InputInt2(tr("From (h,m)","Desde (h,m)"),start))p.start=60*std::clamp(start[0],0,23)+std::clamp(start[1],0,59);
                    ImGui::SameLine();ImGui::SetNextItemWidth(130);if(ImGui::InputInt2(tr("To (h,m)","Hasta (h,m)"),end))p.end=60*std::clamp(end[0],0,23)+std::clamp(end[1],0,59);
                    ImGui::TextDisabled("%s",tr("Local time. Equal times = 24 h; overnight supported.","Hora local. Horas iguales = 24 h; admite horario nocturno."));
                }
                ImGui::TextUnformatted(tr("Click the zones to include/exclude:","Pulsa las zonas que quieras incluir/excluir:"));
                zones(app,s.selected,p);
                const auto* stream=streamFor(app,s.selected);
                if(stream&&stream->worker){
                    const auto obs=stream->worker->motionObservation();
                    if(obs.state==2)ImGui::Text("%s: %.1f%%",tr("Recent change","Cambio reciente"),obs.score/10.f);
                    else if(obs.state==3)ImGui::TextColored(ImVec4(1,.6f,.2f,1),"%s",tr("GPU sampling unavailable","Muestreo GPU no disponible"));
                    else if(obs.state==1)ImGui::TextDisabled("%s",tr("Sampling / warming up","Muestreo / estabilizando"));
                }
                ImGui::TextWrapped("%s",tr("Detection uses the live picture (2 samples/s), not Xiaomi's native AI. Pre-record starts from a buffered keyframe.",
                    "Detecta cambios de la imagen en directo (2 muestras/s), no la IA nativa de Xiaomi. La pregrabación comienza desde un fotograma clave del búfer."));
            }else ImGui::TextDisabled("%s",tr("No configured cameras","No hay cámaras configuradas"));
            ImGui::EndTabItem();
        }
        if(ImGui::BeginTabItem(tr("Event history","Historial de eventos"),nullptr,s.historyTab?ImGuiTabItemFlags_SetSelected:0)){
            s.historyTab=false;
            s.unread=0;
            ImGui::SetNextItemWidth(200);
            std::string display=tr("All cameras","Todas las cámaras");
            for(auto& c:app.config().cameras)if(key(c)==s.filter)display=c.label();
            if(ImGui::BeginCombo("##filtercam",display.c_str())){
                if(ImGui::Selectable(tr("All cameras","Todas las cámaras"),s.filter.empty()))s.filter.clear();
                for(auto& c:app.config().cameras){auto id=key(c);ImGui::PushID(id.c_str());
                    if(ImGui::Selectable(c.label().c_str(),id==s.filter))s.filter=id;
                    ImGui::PopID();}
                ImGui::EndCombo();
            }
            ImGui::SameLine();ImGui::SetNextItemWidth(135);
            ImGui::InputTextWithHint("##date","YYYY-MM-DD",s.date,sizeof(s.date));
            ImGui::TextDisabled("%s",tr("Most recent 1000 events; retention only affects catalogued event MKVs.","Últimos 1000 eventos; la conservación solo afecta a los MKV de eventos registrados."));
            if(ImGui::Button(tr("Open motion snapshots","Abrir capturas de movimiento"))){
                auto root=app.config().recordingsDirectory()/L"Motion Events";
                std::error_code ec;std::filesystem::create_directories(root,ec);
                if(!ec)ShellExecuteW(nullptr,L"open",root.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
            }
            ImGui::SameLine();
            if(ImGui::Button(tr("Open event videos","Abrir vídeos de eventos"))){
                auto dir=eventRecording::root(app.config().recordingsDirectory());
                std::error_code ec;std::filesystem::create_directories(dir,ec);
                if(!ec)ShellExecuteW(nullptr,L"open",dir.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
            }
            if(ImGui::BeginChild("##history",ImVec2(0,435),true)){
                for(auto& e:s.history){
                    if(!s.filter.empty()&&e.camera!=s.filter)continue;
                    if(s.date[0]&&e.time.find(s.date)!=0)continue;
                    ImGui::PushID(static_cast<int>(e.id));
                    ImGui::Text("%s  |  %s",e.time.c_str(),e.label.c_str());
                    ImGui::TextDisabled("%s: %.1f%%  |  %s: %s  |  %s: %s",tr("Change","Cambio"),e.score/10.f,
                        tr("Auto record","Grabación automática"),e.record?tr("Requested by settings","Configurada"):tr("Off","No"),
                        tr("Snapshot","Captura"),captureLabel(e.capture));
                    if(!e.capture.empty()&&e.capture.find(':')!=std::string::npos)ImGui::SetItemTooltip("%s",e.capture.c_str());
                    if(e.capture.ends_with(".png")){
                        ImGui::SameLine();
                        if(ImGui::SmallButton(tr("Open snapshot","Abrir captura"))&&!openCapture(app,e.capture))
                            s.error=tr("Capture is unavailable in the current recording folder","La captura no está disponible en la carpeta actual");
                    }
                    if(e.covered)ImGui::TextDisabled("%s",tr("Covered by an existing recording","Cubierto por una grabación existente"));
                    for(size_t i=0;i<e.clips.size();++i){
                        ImGui::PushID(static_cast<int>(i));
                        auto path=validClip(app,e.clips[i]);
                        auto fileName=std::filesystem::u8path(e.clips[i]).filename();
                        ImGui::TextWrapped("%s",utf8(fileName).c_str());
                        if(path.empty())ImGui::TextDisabled("%s",tr("Unavailable or expired","No disponible o caducado"));
                        else{
                            if(ImGui::SmallButton(tr("Play MKV","Reproducir MKV")))playPath=path;
                            ImGui::SameLine();
                            if(ImGui::SmallButton(tr("External player","Reproductor externo")))
                                ShellExecuteW(nullptr,L"open",path.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
                        }
                        ImGui::PopID();
                    }
                    ImGui::Separator();ImGui::PopID();
                }
                if(s.history.empty())ImGui::TextDisabled("%s",tr("No events yet","Todavía no hay eventos"));
            }ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if(ImGui::BeginTabItem(tr("Retention","Conservación"))){
            ImGui::TextWrapped("%s",tr("Optional cleanup of only this app's finalized R54 event MKVs. Manual, scheduled, global recordings and snapshots are never eligible.",
               "Limpieza opcional de los MKV de eventos R54 ya cerrados. No afecta a vídeos manuales, programados, globales ni capturas."));
            ImGui::InputInt(tr("Keep days (0 = never delete)","Conservar días (0 = nunca borrar)"),&s.draftDays);
            s.draftDays=std::clamp(s.draftDays,0,3650);
            if(s.draftDays>0){
                ImGui::TextColored(ImVec4(1,.6f,.2f,1),"%s",tr("PERMANENT deletion after this age","BORRADO DEFINITIVO al superar esta antigüedad"));
                ImGui::Checkbox(tr("I authorize automatic permanent deletion of catalogued expired event MKVs",
                    "Autorizo el borrado definitivo automático de MKV de eventos registrados y caducados"),&s.confirmRetention);
            }
            ImGui::Text("%s: %zu",tr("Catalogued files","Archivos registrados"),s.catalog.size());
            ImGui::Text("%s: %zu",tr("Removed this session","Borrados en esta sesión"),s.removed);
            ImGui::TextWrapped("%s",tr("Only files on the current local fixed disk, with unchanged Windows file identity. Network drives, junctions and unregistered files are skipped. Checks hourly.",
                "Solo archivos del disco fijo local actual cuya identidad de Windows no ha cambiado. Omite red, enlaces y archivos no registrados. Revisión cada hora."));
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    if(!s.error.empty())ImGui::TextWrapped("%s",s.error.c_str());
    if(ImGui::Button(tr("Save","Guardar"))){
        if(s.draftDays>0&&!s.confirmRetention)s.error=tr("Confirm permanent deletion or set days to 0","Confirma el borrado definitivo o pon los días a 0");
        else{
            auto old=s.prefs;int oldDays=s.retentionDays;s.prefs=s.draft;s.retentionDays=s.draftDays;
            if(save()){cancelCleanup();s.lastCleanup=0;ImGui::CloseCurrentPopup();}
            else{s.prefs=std::move(old);s.retentionDays=oldDays;s.error=tr("Could not save settings","No se pudo guardar la configuración");}
        }
    }
    ImGui::SameLine();if(ImGui::Button(tr("Close without saving","Cerrar sin guardar")))ImGui::CloseCurrentPopup();
    if(!playPath.empty()&&app.openRecordingFile(playPath))ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
}
