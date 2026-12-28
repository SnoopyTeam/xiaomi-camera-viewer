#pragma once
#include "media/VideoDecoder.h"
#include "render/VideoFrameTexture.h"
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
extern "C" {
#include <libavutil/frame.h>
}

namespace xv::relaycheck {
struct Outcome {
    int code=10;
    std::shared_ptr<AVFrame> picture;
    Json stats;
};
struct Check {
    std::future<Outcome> task;
    std::atomic<bool> cancel{false};
    std::atomic<int> phase{0};
    uint64_t began=0;
    int result=-1;
    Json stats;
    VideoFrameTexture texture;
    std::mutex frameMutex;
    std::shared_ptr<AVFrame> latest;
    std::atomic<uint64_t> decoded{0};
    std::atomic<uint64_t> openedAt{0};
    uint64_t shown=0;
    std::string label,model,channel,quality;
    bool high=false;
    void discardFrame(){
        std::scoped_lock lock(frameMutex);
        latest.reset();
    }
    void present(App& app){
        std::shared_ptr<AVFrame> frame;
        {
            std::scoped_lock lock(frameMutex);
            frame=std::move(latest);
        }
        if(frame && !cancel && texture.update(app.gpu(),frame.get())) {
            ++shown;
            if(shown==1) XV_INFO("CS2 first frame model={} lens={} quality={} size={}x{} elapsed_ms={}",model,channel,quality,texture.width(),texture.height(),GetTickCount64()-began);
        }
    }
    void image(){
        if(!texture.ready())return;
        float w=std::max(1.f,std::min(640.f,ImGui::GetContentRegionAvail().x));
        ImGui::Image(reinterpret_cast<ImTextureID>(texture.view()),{w,w*texture.height()/texture.width()});
    }

    Outcome read(D3D11Context& gpu, const Json& request) {
        auto& bridge=Bridge::instance();
        Json info;
        auto stream=bridge.openStream(request,info);
        if(!stream){
            const auto code=responseError(info);
            if(code=="CS2-04" && info.contains("greeting") && info["greeting"].is_object())
                return {4,{},info["greeting"]};
            for(int i=0;i<10;++i)
                if(code==std::format("CS2-{:02}",i))return {i};
            return {9};
        }
        struct Guard{
            Bridge::Stream s;
            ~Guard(){Bridge::instance().closeStream(s);}
        } guard{stream};
        if(cancel || info.value("protocol",std::string{})!="cs2-relay") return {9};
        phase=1;openedAt=GetTickCount64();
        std::vector<uint8_t> buffer;
        XmbFrame meta{};
        VideoDecoder decoder;
        Outcome out;
        while(!cancel && GetTickCount64()-openedAt.load()<60000 && bridge.readFrame(stream,buffer,meta)){
            if(cancel || meta.kind!=XMB_KIND_VIDEO || !meta.size || meta.size>buffer.size())continue;
            phase=2;
            if(!decoder.isOpen()){
                out.code=11;
                if(!meta.keyframe)continue;
                std::string err;
                if(!decoder.open(gpu,meta.codec,err))return {12};
            }
            out.code=12;
            decoder.decode(buffer.data(),meta.size,meta.pts_ms,[&](const AVFrame* f){
                if(!cancel && f && f->width>0 && f->height>0 && !f->decode_error_flags && !(f->flags&AV_FRAME_FLAG_CORRUPT)){
                    std::shared_ptr<AVFrame> next(av_frame_clone(f),[](AVFrame* p){av_frame_free(&p);});
                    if(next){
                        std::scoped_lock lock(frameMutex);
                        latest=std::move(next);
                        ++decoded;
                    }
                }
            });
            if(decoded)out.code=100;
        }
        if(decoded)out.code=100;
        return out;
    }
    void clear(bool wait){
        cancel=true;
        if(task.valid() && (wait || task.wait_for(std::chrono::seconds(0))==std::future_status::ready)){
            try{task.get();}catch(...){}
        }
        result=-1;
        discardFrame();
        texture.reset();
    }
    void panel(App& app){
        bool es=i18n::spanish;
        present(app);
        if(task.valid() && task.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            try{
                auto out=task.get();
                if(!cancel || decoded){
                    result=out.code;
                    stats=std::move(out.stats);
                    if(result==4 && stats.is_object()) XV_INFO("CS2 greeting counters {}",stats.dump());
                    present(app);
                    if(result==100 && !texture.ready())result=13;
                }
            }catch(...){result=14;}
            if(!label.empty())XV_INFO("CS2 test model={} lens={} quality={} result={} decoded={} displayed={} width={} height={} elapsed_ms={} stopped={}",model,channel,quality,result,decoded.load(),shown,texture.width(),texture.height(),GetTickCount64()-began,cancel.load());
        }
        ImGui::SeparatorText(es?"Prueba remota CS2":"Remote CS2 test");
        ImGui::TextWrapped("%s",es?"Video remoto durante 60 s por lente. Sin audio ni alternativa LAN.":"Remote video for 60 s per lens. Silent, no LAN fallback.");
        if(task.valid()){
            const auto stage=phase.load();
            ImGui::Text("%s  %llu s",cancel?(es?"Cerrando":"Closing"):stage==0?(es?"Conectando":"Connecting"):stage==1?(es?"Esperando video":"Waiting for video"):(es?"Decodificando":"Decoding"),(GetTickCount64()-began)/1000);
            ImGui::TextUnformatted(label.c_str());
            if(texture.ready()){
                ImGui::TextColored(theme::kLive,"CS2 | %ux%u | %llu frames",texture.width(),texture.height(),(unsigned long long)decoded.load());
                image();
            }
            ImGui::BeginDisabled(cancel);
            if(ImGui::Button(es?"Detener":"Stop test"))cancel=true;
            ImGui::EndDisabled();
            return;
        }
        ImGui::Checkbox(es?"Alta calidad (experimental)":"High quality (experimental)",&high);
        for(const auto& camera:app.config().cameras){
            if(camera.did.empty() || (camera.model!="chuangmi.camera.021a04" && camera.model!="chuangmi.camera.072ae2" && camera.model!="chuangmi.camera.075ae1" && camera.model!="isa.camera.hlc8a"))continue;
            ImGui::PushID((camera.did+"/"+camera.channel).c_str());
            ImGui::BeginDisabled(!app.config().account.valid());
            if(ImGui::Button(((es?"Probar CS2 | ":"Test CS2 | ")+camera.label()).c_str())){
                texture.reset();discardFrame();cancel=false;phase=0;result=-1;stats=Json{};began=GetTickCount64();openedAt=0;decoded=0;shown=0;
                model=camera.model;label=camera.label();channel=camera.channel=="1"?"1":"0";quality=high?"hd":"sd";
                Json req={{"user_id",app.config().account.userId},{"did",camera.did},{"model",model},{"channel",channel},{"quality",quality},{"relay_test",true}};
                try{task=std::async(std::launch::async,[this,&app,req]{return read(app.gpu(),req);});}
                catch(...){result=14;}
            }
            ImGui::EndDisabled();
            ImGui::PopID();
            if(task.valid())break;
        }
        if(result==100 && texture.ready()){
            ImGui::TextUnformatted(label.c_str());
            ImGui::TextColored(theme::kLive,"%s | %ux%u | %llu frames",es?"Prueba finalizada":"Test ended",texture.width(),texture.height(),(unsigned long long)decoded.load());
            image();
            if(ImGui::Button(es?"Ocultar imagen":"Hide image"))clear(false);
        }else if(result>=0 && result<=14){
            static const char* messages[][2]={
              {"Account or camera","Cuenta o camara"},{"MISS / CS2 parameters","Parametros MISS / CS2"},
              {"UDP socket","Socket UDP"},{"No eligible relay","Sin servidor de enlace disponible"},
              {"No relay greeting confirmed","Sin confirmacion del servidor de enlace"},{"Session port","Puerto de sesion"},
              {"Camera did not join","La camara no se ha unido"},{"Session link","Enlace de sesion"},
              {"MISS authentication","Autenticacion MISS"},{"Stream start","Inicio de video"},
              {"No video received","Sin video recibido"},{"No keyframe","Sin fotograma clave"},
              {"Video decoder","Decodificador de video"},{"Image display","Presentacion de imagen"},{"Internal error","Error interno"}};
            ImGui::Text("CS2-%02d  %s",result,messages[result][es?1:0]);
            if(result==4 && stats.is_object()){
                auto n=[&](const char* key){return stats.value(key,0);};
                ImGui::Text(es?"Servidores %d | Registros enviados %d | Saludos enviados %d | Recibidos %d | Errores de envio %d | Errores de lectura %d":
                    "Relays %d | Registrations sent %d | Greetings sent %d | Received %d | Send errors %d | Read errors %d",
                    n("Relays"),n("Registrations"),n("Greetings"),n("Received"),n("WriteErrors"),n("ReadErrors"));
                ImGui::Text(es?"Formato incorrecto %d | Otro mensaje %d | Saludo desde otro puerto %d | Relleno %d":
                    "Invalid frames %d | Other messages %d | Greeting from other port %d | Padded %d",
                    n("Invalid"),n("Other"),n("WrongPort"),n("Padded"));
            }
        }
    }
};
inline Check& check(){static Check c;return c;}
} // namespace xv::relaycheck
