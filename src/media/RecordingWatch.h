#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace xv::recording {
enum class WatchNotice { None,Stopped,Resumed };
struct RecordingWatch {
    static constexpr uint64_t timeoutMs=45000;
    bool watching=false,alerted=false;
    uint64_t lastProgress=0,bytes=0;
    int64_t duration=0;
    std::string file;
    WatchNotice observe(bool expected,bool writing,std::string_view path,uint64_t size,int64_t ms,uint64_t now){
        if(!expected){*this={};return WatchNotice::None;}
        if(!watching){watching=true;lastProgress=now;}
        const bool progress=writing&&!path.empty()&&(path!=file||size>bytes||ms>duration);
        if(writing){file=path;bytes=size;duration=ms;}
        else{file.clear();bytes=0;duration=0;}
        if(progress){lastProgress=now;if(alerted){alerted=false;return WatchNotice::Resumed;}}
        if(!alerted&&now>=lastProgress&&now-lastProgress>=timeoutMs){alerted=true;return WatchNotice::Stopped;}
        return WatchNotice::None;
    }
};
}
