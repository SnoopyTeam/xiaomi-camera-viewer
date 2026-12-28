#pragma once
#include "ui/CloudRoute.h"
#include "app/Log.h"
#include <future>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.Media.Streaming.Adaptive.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#pragma comment(lib,"windowsapp.lib")

namespace xv::remote {
struct Request {
    std::string user,did;
    Route r;
    int lens=0;
    std::string model;
    bool direct=false;
    int quality=2;
    std::shared_ptr<std::atomic<bool>> cancelled;
    Json call(int action,Json input=Json::array()) const {
        return Bridge::instance().call("miot.action",Json{{"user_id",user},{"did",did},
            {"siid",r.service},{"aiid",action},{"in",input}});
    }
};
inline bool accepted(const Json& j) {
    return responseOk(j) && j.contains("result") && j["result"].is_object()
        && j["result"].value("code",-1)==0;
}
struct Answer {
    std::string url;
    int status=0;
    bool started=false;
    int code=0;
};
inline Answer open(Request req) {
    Answer answer;
    try {
        if(req.direct) {
            auto list=Bridge::instance().call("device.list",Json{{"user_id",req.user}});
            if(!responseOk(list) || !list.contains("devices") || !list["devices"].is_array()) {
                answer.status=11; return answer;
            }
            if(!listed(list,req.did,req.model)) {answer.status=12;return answer;}
        } else {
        auto check=req.call(req.r.query);
        if(!accepted(check)) {
            answer.status=1;
            if(check.contains("result") && check["result"].is_object()) answer.code=check["result"].value("code",0);
            return answer;
        }
        auto state=output(check,9);
        if(state!=1) { answer.status=state==2?2:3; return answer; }
        }
        if(req.cancelled && *req.cancelled) {answer.status=13;return answer;}
        auto reply=req.call(req.r.start,inputs(req.r,req.lens,req.quality));
        if(!accepted(reply)) {
            answer.status=4;
            if(reply.contains("result") && reply["result"].is_object()) answer.code=reply["result"].value("code",0);
            return answer;
        }
        answer.started=true;
        auto url=output(reply,5);
        if(!url.is_string() || url.get_ref<const std::string&>().empty()) answer.status=5;
        else if(!trusted(url.get_ref<const std::string&>())) answer.status=6;
        else answer.url=url.get<std::string>();
    } catch(...) {answer.status=7;}
    return answer;
}
using Player=winrt::Windows::Media::Playback::MediaPlayer;
namespace adaptive=winrt::Windows::Media::Streaming::Adaptive;
struct MediaReport {
    std::atomic<int> hr{0},http{0},failures{0};
};
struct Preview {
    std::shared_ptr<MediaReport> report;
    winrt::Windows::Foundation::IAsyncOperation<adaptive::AdaptiveMediaSourceCreationResult> opening{nullptr};
    winrt::Windows::Foundation::Uri uri{nullptr};
    winrt::Windows::Web::Http::HttpClient httpClient{nullptr};
    uint64_t retryAt=0;
    int attempts=0,frames=0;
    void fetch() {
        retryAt=0;
        ++attempts;
        opening=adaptive::AdaptiveMediaSource::CreateFromUriAsync(uri,httpClient);
    }
    void fail(int reason) {
        status=reason;
        XV_WARN("HLS playback service {} stage {} HTTP {} HRESULT 0x{:08X} frames {} segment errors {}",req.r.service,status,report->http.load(),unsigned(report->hr.load()),frames,report->failures.load());
        stop();
    }
    Request req;
    std::string label;
    std::future<Answer> pending;
    bool cancel=false, started=false, stopping=false, initialized=false;
    int status=0, code=0;
    Player player{nullptr};
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface surface{nullptr};
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    std::shared_ptr<std::atomic<int>> signal;
    uint64_t since=0, opened=0;
    float aspect=1.77f;
    void stop() {
        cancel=true;
        if(req.cancelled) *req.cancelled=true;
        if(opening) {
            try { opening.Cancel(); } catch(...) {}
            opening=nullptr;
        }
        uri=nullptr; retryAt=0;
        if(player) {
            try { player.Close(); } catch(...) {}
            player=nullptr;
        }
        httpClient=nullptr;
        surface=nullptr;
        view.Reset();
        if(initialized) { RoUninitialize(); initialized=false; }
        if(started) {
            started=false;
            stopping=true;
            pending=std::async(std::launch::async,[r=req]{
                Answer a;
                try {if(!accepted(r.call(r.r.stop))) a.status=10;} catch(...) {a.status=10;}
                return a;
            });
        }
    }
    void poll(bool wait) {
        if(!pending.valid() || (!wait && pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready)) return;
        Answer a=pending.get();
        if(stopping) {stopping=false; if(a.status) {status=a.status;XV_WARN("HLS stop unconfirmed");} return;}
        started=a.started;
        status=a.status;
        code=a.code;
        XV_INFO("HLS {} service {} lens {} result {} code {}",req.direct?"direct":"normal",req.r.service,req.lens,status,code);
        report.reset();
        if(cancel || status) {stop();return;}
        report=std::make_shared<MediaReport>();
        attempts=frames=0;
        try {
            winrt::check_hresult(RoInitialize(RO_INIT_SINGLETHREADED));
            initialized=true;
            player=Player();
            player.AutoPlay(false);
            player.IsMuted(true);
            player.IsVideoFrameServerEnabled(true);
            signal=std::make_shared<std::atomic<int>>(0);
            player.MediaFailed([s=signal,r=report](auto const&,auto const& e){
                try {r->hr=e.ExtendedErrorCode().value;} catch(...) {}
                *s=-2;
            });
            player.MediaEnded([s=signal](auto const&,auto const&){*s=-1;});
            player.VideoFrameAvailable([s=signal](auto const&,auto const&){
                int idle=0;s->compare_exchange_strong(idle,1);
            });
            uri=winrt::Windows::Foundation::Uri(winrt::to_hstring(a.url));
            namespace filters=winrt::Windows::Web::Http::Filters;
            filters::HttpBaseProtocolFilter filter;
            filter.CacheControl().ReadBehavior(filters::HttpCacheReadBehavior::NoCache);
            filter.CacheControl().WriteBehavior(filters::HttpCacheWriteBehavior::NoCache);
            filter.AllowUI(false);
            httpClient=winrt::Windows::Web::Http::HttpClient(filter);
            httpClient.DefaultRequestHeaders().TryAppendWithoutValidation(L"Cache-Control",L"no-cache, no-store");
            opened=since=GetTickCount64();
            retryAt=opened+manifestTimes[0]*1000;
            XV_INFO("HLS waiting for playlist, service {} profile {}p",req.r.service,req.quality==1?1080:720);
        } catch(const winrt::hresult_error& e) {report->hr=e.code().value;fail(8);}
          catch(...) {fail(8);}
    }
    void frame(App& app,float width=700.f,float height=0.f) {
        if(!player) return;
        try {
            auto now=GetTickCount64();
            if(*signal<0) {fail(*signal==-2?15:16);return;}
            if(now-opened>=180000) {fail(17);return;}
            if(opening || retryAt) {
                if(now-opened>=65000) {fail(14);return;}
            } else if(now-since>35000) {fail(frames?18:9);return;}
            if(retryAt) {
                if(now>=retryAt) fetch();
                return;
            }
            if(opening) {
                using winrt::Windows::Foundation::AsyncStatus;
                if(opening.Status()==AsyncStatus::Started) return;
                auto result=opening.GetResults();
                opening=nullptr;
                auto response=result.HttpResponseMessage();
                int http=response?int(response.StatusCode()):0;
                report->http=http;
                report->hr=result.ExtendedError().value;
                XV_INFO("HLS manifest attempt {} status {} HTTP {} HRESULT 0x{:08X}",attempts,int(result.Status()),http,unsigned(report->hr.load()));
                if(result.Status()!=adaptive::AdaptiveMediaSourceCreationStatus::Success) {
                    if(retryManifest(http,attempts)) {
                        retryAt=std::max<uint64_t>(now+1500,opened+manifestTimes[attempts]*1000);
                        return;
                    }
                    fail(14);return;
                }
                auto source=result.MediaSource();
                source.DownloadFailed([r=report](auto const&,auto const& e){
                    ++r->failures;
                    try {
                        auto res=e.HttpResponseMessage();
                        r->http=res?int(res.StatusCode()):0;
                        r->hr=e.ExtendedError().value;
                    } catch(...) {}
                });
                player.Source(winrt::Windows::Media::Core::MediaSource::CreateFromAdaptiveMediaSource(source));
                player.Play();
                since=GetTickCount64();
                return;
            }
            int ready=1;
            if(signal->compare_exchange_strong(ready,0)) {
                if(!surface) {
                    auto session=player.PlaybackSession();
                    auto w=session.NaturalVideoWidth(),h=session.NaturalVideoHeight();
                    if(!w || !h) return;
                    aspect=float(w)/h;
                    D3D11_TEXTURE2D_DESC desc{};
                    desc.Width=std::min(w,1920u);
                    desc.Height=std::clamp(unsigned(desc.Width/aspect),1u,1080u);
                    desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
                    desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
                    desc.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
                    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
                    auto* device=app.gpu().device();
                    winrt::check_hresult(device->CreateTexture2D(&desc,nullptr,&texture));
                    Microsoft::WRL::ComPtr<IDXGISurface> dx;
                    winrt::check_hresult(texture.As(&dx));
                    winrt::check_hresult(CreateDirect3D11SurfaceFromDXGISurface(dx.Get(),
                        reinterpret_cast<IInspectable**>(winrt::put_abi(surface))));
                    winrt::check_hresult(device->CreateShaderResourceView(texture.Get(),nullptr,&view));
                }
                player.CopyFrameToVideoSurface(surface);
                if(++frames==1) XV_INFO("HLS first frame service {} after {} ms",req.r.service,GetTickCount64()-opened);
                since=GetTickCount64();
            }
            if(view) {
                float w=height>0?std::min(width,height*aspect):std::max(1.f,std::min(ImGui::GetContentRegionAvail().x,width));
                if(height>0){
                    auto pos=ImGui::GetCursorScreenPos();
                    ImGui::SetCursorScreenPos({pos.x+(width-w)*.5f,pos.y+(height-w/aspect)*.5f});
                }
                ImGui::Image(reinterpret_cast<ImTextureID>(view.Get()),{w,w/aspect});
            }
        } catch(const winrt::hresult_error& e) {report->hr=e.code().value;fail(8);}
          catch(...) {fail(8);}
    }
};
inline Preview& preview(){static Preview p;return p;}
inline void close(bool wait) {
    auto& p=preview();
    p.stop();
    do {p.poll(wait);} while(wait && p.pending.valid());
}
struct GridMode {
    std::string did,user;
    int mode=0;
    bool owns=false;
    uint64_t seen=0,down=0,next=0;
};
inline GridMode grid;
inline void maintain(App& app){
    auto& p=preview();
    if(grid.user!=app.config().account.userId) grid={};
    if(grid.owns && (app.screen()!=Screen::Grid || GetTickCount64()-grid.seen>1500)){
        close(false);
        grid.owns=false;
        grid.down=0;
    }
    if(!grid.owns && app.screen()!=Screen::Cameras) close(false);
}
inline bool tile(App& app,CameraStream& s,bool live,float w,float h){
    auto& g=grid;
    if(!g.mode || s.config.did!=g.did || s.config.model!="isa.camera.hlc8a" || !s.config.enabled ||
       s.pausedForSd || !app.config().account.valid() || app.config().account.userId!=g.user) return false;
    auto& p=preview();
    auto now=GetTickCount64();
    g.seen=now;
    if(!wantsCloud(g.mode,live,now,g.down)){
        if(g.owns){close(false);g.owns=false;}
        return false;
    }
    p.poll(false);
    if(!p.pending.valid() && !p.started){
        if(g.owns && !g.next) g.next=now+(p.status==17?2500:60000);
        if(!g.owns || now>=g.next){
            g.owns=true;g.next=0;
            p.cancel=false;p.status=0;p.code=0;
            p.label=s.config.label();
            p.req={g.user,g.did,route(s.config.model),0,s.config.model,true,2,std::make_shared<std::atomic<bool>>(false)};
            p.pending=std::async(std::launch::async,open,p.req);
        }
    }
    if(g.owns && p.started) p.frame(app,w,h);
    if(!p.view){
        if(g.owns && p.status) ImGui::Text("HLS-%02d (%d)",p.status,p.code);
        else ImGui::TextUnformatted("Xiaomi HLS ...");
    }
    return true;
}
inline void panel(App& app) {
    auto& p=preview();
    p.poll(false);
    bool es=i18n::spanish;
    ImGui::SeparatorText(es?"Xiaomi Online · HLS experimental":"Xiaomi Online · Experimental HLS");
    ImGui::TextWrapped("%s",es?"Prueba de vídeo sin sonido mediante Xiaomi. Al salir se solicita el cierre. La cámara puede rechazar el acceso.":"Silent video test via Xiaomi. Leaving requests a stop. The camera may deny access.");

    static bool full=false,index10=false;
    ImGui::BeginDisabled(p.pending.valid() || p.started);
    ImGui::Checkbox(es?"Duales: probar indice 10 en lente 2 (experimental)":"Dual: test index 10 on lens 2 (experimental)",&index10);
    ImGui::Checkbox(es?"Solicitar 1080p (experimental)":"Request 1080p (experimental)",&full);
    ImGui::EndDisabled();
    bool any=false;
    for(auto& c:app.config().cameras) {
        auto r=route(c.model);
        if(!r.service) continue;
        const auto label=(es?"Probar ":"Test ")+c.label();
        if(any && ImGui::GetItemRectMax().x+ImGui::CalcTextSize(label.c_str()).x+40 <
           ImGui::GetCursorScreenPos().x+ImGui::GetContentRegionAvail().x) ImGui::SameLine();
        ImGui::PushID(&c);
        ImGui::BeginDisabled(p.pending.valid() || p.started || !app.config().account.valid());
        if(ImGui::Button(label.c_str())) {
            p.cancel=false;p.status=0;p.code=0;
            p.label=c.label();
            p.req={app.config().account.userId,c.did,r,c.channel=="1"?(index10?10:1):0,c.model,false,full?1:2,std::make_shared<std::atomic<bool>>(false)};
            p.pending=std::async(std::launch::async,open,p.req);
        }
        ImGui::EndDisabled();
        ImGui::PopID();
        any=true;
    }
    if(!any) ImGui::TextDisabled("%s",es?"Añade una cámara compatible a la cuadrícula":"Add a supported camera to the grid");
    if(!p.label.empty() && p.req.user==app.config().account.userId && (p.pending.valid() || p.started || p.status))
        ImGui::TextDisabled("%s  /  %s",p.label.c_str(),p.req.direct?(es?"Inicio directo":"Direct start"):(es?"Consulta previa":"Preflight"));
    if(p.pending.valid() || p.started) {
        if(!p.cancel && ImGui::Button(es?"Cerrar prueba":"Close test")) p.stop();
        ImGui::SameLine();
        ImGui::TextDisabled("%s",p.cancel?(es?"Cerrando...":"Closing..."):
            p.view?(es?"Vídeo HLS":"HLS video"):(es?"Esperando a Xiaomi...":"Waiting for Xiaomi..."));
        p.frame(app);
        if(p.player && !p.frames) {
            auto now=GetTickCount64();
            auto remaining=p.retryAt>now?(p.retryAt-now+999)/1000:0;
            ImGui::TextDisabled("%s  %dp  %d / %d  HTTP %d  %llus",
                p.opening||p.retryAt?"HLS":(es?"Esperando vídeo":"Waiting for video"),
                p.req.quality==1?1080:720,p.attempts,maxAttempts,p.report->http.load(),
                (unsigned long long)((now-p.opened)/1000));
            if(remaining) {
                ImGui::SameLine();
                ImGui::TextDisabled(es?"Próximo intento en %llus":"Next attempt in %llus",(unsigned long long)remaining);
            }
        }
    }
    if(p.status) {
        const char* messages[][2]={{"",""},{"Configuration request failed","Falló la consulta a Xiaomi"},
            {"Stream in use","Transmisión ocupada"},{"Stream unavailable","Transmisión no disponible"},
            {"Start request failed","Falló la solicitud de vídeo"},{"No URL returned","Sin dirección de vídeo"},
            {"Unverified video address","Dirección de vídeo sin verificar"},{"Invalid response","Respuesta no válida"},
            {"Windows playback error","Error de reproducción en Windows"},{"No first frame after 35 s","Sin primer fotograma tras 35 s"},
            {"Stop unconfirmed","Cierre sin confirmar"},{"Account lookup failed","Falló la consulta de la cuenta"},
            {"Camera missing or model mismatch in account","Cámara ausente o modelo distinto en la cuenta"},
            {"Cancelled","Cancelado"},{"Playlist unavailable","Lista HLS no disponible"},
            {"Windows media failure","Fallo multimedia de Windows"},{"Stream ended","Fin de emisión"},
            {"Three-minute test complete","Fin de prueba de tres minutos"},{"Video stalled","Vídeo detenido"}};
        ImGui::TextColored(theme::kFailed,"HLS-%02d  %s  (%d)",p.status,messages[p.status][es],p.code);
        if(p.report) ImGui::TextDisabled("HTTP %d   HRESULT 0x%08X   %s %d",p.report->http.load(),unsigned(p.report->hr.load()),es?"Fotogramas":"Frames",p.frames);
        if(p.status==14 && p.report && p.report->http==404)
            ImGui::TextWrapped("%s",es?"Xiaomi devolvió una URL, pero la lista no está disponible (404).":"Xiaomi returned a URL but the playlist is unavailable (404).");
        if(p.code==-704090001) ImGui::TextWrapped("%s",es?"Xiaomi indica dispositivo no encontrado.":"Xiaomi reported device not found.");
        if(p.code==-706012015) ImGui::TextWrapped("%s",es?"Xiaomi no pudo ejecutar la acción.":"Xiaomi could not execute the action.");
        if(!p.pending.valid() && !p.started && !p.req.direct && allowDirect(p.status,p.code)
           && app.config().account.valid() && p.req.user==app.config().account.userId &&
           std::any_of(app.config().cameras.begin(),app.config().cameras.end(),[&](const auto& c){
               return c.did==p.req.did && c.model==p.req.model && (c.channel=="1")==(p.req.lens!=0);
           })) {
            ImGui::TextWrapped("%s",es?"Solo si Google Home no está reproduciendo esta cámara. Verifica la cuenta y pide vídeo HLS sin consultar el estado previo.":"Only if Google Home is not streaming this camera. Checks your account and requests HLS without the status query.");
            if(ImGui::Button(es?"Probar inicio directo":"Test direct start")) {
                p.cancel=false;p.status=0;p.code=0;
                p.req.direct=true;
                p.req.quality=full?1:2;
                p.req.cancelled=std::make_shared<std::atomic<bool>>(false);
                p.pending=std::async(std::launch::async,open,p.req);
            }
        }
    }
}
}
