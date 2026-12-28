#pragma once
#include "bridge/Bridge.h"
#include <string>

namespace xv::remote {
inline bool wantsCloud(int mode,bool localLive,uint64_t now,uint64_t& down){
    if(mode!=2 || localLive){
        down=0;
        return mode==1;
    }
    if(!down) down=now;
    return now-down>=12000;
}
struct Route {
    int service=0, query=0, start=0, stop=0;
    bool dual=false;
};
inline Route route(const std::string& model) {
    if(model=="chuangmi.camera.072ae2") return {24,3,1,2,true};
    if(model=="chuangmi.camera.075ae1") return {19,1,3,4,true};
    if(model=="isa.camera.hlc8a") return {12,3,1,2,false};
    return {};
}
inline bool allowDirect(int status,int code) {
    return status==1 && (code==-704090001 || code==-706012015);
}
inline bool listed(const Json& reply,const std::string& did,const std::string& model) {
    if(did.empty() || !route(model).service || !reply.is_object() || !reply.contains("devices")
        || !reply["devices"].is_array() || !reply.contains("ok") || reply["ok"]!=true) return false;
    for(const auto& d:reply["devices"]) {
        if(d.is_object() && d.contains("did") && d["did"]==did && d.contains("model") && d["model"]==model) return true;
    }
    return false;
}
inline Json inputs(Route r,int lens,int quality=2) {
    return r.dual ? Json::array({quality,lens}) : Json::array({quality});
}
inline constexpr int manifestTimes[]={2,5,9,14,20,28,38,50};
inline constexpr int maxAttempts=sizeof(manifestTimes)/sizeof(manifestTimes[0]);
inline bool retryManifest(int http,int attempts) {
    return attempts>0 && attempts<maxAttempts && (http==0 || http==404 || http==408 || http==425 || http==502 || http==503 || http==504);
}
inline Json output(const Json& reply,int piid) {
    if(!reply.is_object() || !reply.contains("result")) return {};
    const auto& result=reply.at("result");
    if(!result.is_object() || !result.contains("out") || !result.at("out").is_array()) return {};
    for(auto& row:result.at("out")) {
        if(row.is_object() && row.contains("piid") && row.at("piid")==piid &&
           row.contains("value")) return row.at("value");
    }
    const auto& list=result.at("out");
    if(!list.empty() && !list.front().is_object()) return list.front();
    return {};
}
inline bool trusted(const std::string& url) {
    if(!url.starts_with("https://") || url.size()>8192 ||
       url.find_first_of("\\ \t\r\n")!=std::string::npos || url.find('\0')!=std::string::npos) return false;
    auto end=url.find('/',8);
    if(end==std::string::npos) return false;
    auto host=url.substr(8,end-8);
    if(host.ends_with(":443")) host.resize(host.size()-4);
    if(host.empty() || host.front()=='.' || host.find("..")!=std::string::npos ||
       host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.")!=std::string::npos) return false;
    for(std::string domain:{"mi.com","xiaomi.com","mi.io","xiaomi.net","mi-img.com","mijia.tech"}) {
        if(host==domain || host.ends_with("."+domain)) return true;
    }
    return false;
}
}
