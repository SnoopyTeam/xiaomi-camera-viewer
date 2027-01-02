#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>

namespace xv::motion {
inline constexpr int width=160,height=90,columns=8,rows=5;
inline constexpr size_t pixels=size_t(width)*height;
inline constexpr uint64_t allZones=(uint64_t{1}<<(columns*rows))-1;
using Image=std::array<uint8_t,pixels>;
constexpr int cell(int x,int y) { return y*rows/height*columns+x*columns/width; }
constexpr bool selected(uint64_t mask,int x,int y) { return (mask&(uint64_t{1}<<cell(x,y)))!=0; }
constexpr uint64_t settings(bool enabled,int sensitivity,uint64_t mask) {
    return enabled ? (uint64_t(std::clamp(sensitivity,1,100))<<40)|(mask&allZones) : 0;
}
struct Reading { bool hit=false; int permille=0; };
class Detector {
    Image previous_{};
    bool ready_=false;
    int hits_=0;
public:
    void reset(){ready_=false;hits_=0;}
    Reading sample(const Image& image,int sensitivity,uint64_t zones) {
        zones &= allZones;
        if(!zones){reset();return {};}
        if(!ready_){previous_=image;ready_=true;return {};}
        std::array<int,511> histogram{};
        int count=0;
        for(int y=0;y<height;++y)for(int x=0;x<width;++x)if(selected(zones,x,y)){
            size_t i=size_t(y)*width+x;++histogram[255+int(image[i])-int(previous_[i])];++count;
        }
        // Median scene-wide brightness change: reject uniform exposure/lighting shifts.
        int median=0,sum=0;
        for(int i=0;i<511;++i){sum+=histogram[i];if(sum*2>=count){median=i-255;break;}}
        const int level=32-std::clamp(sensitivity,1,100)*24/100;
        const int fraction=110-std::clamp(sensitivity,1,100)*100/100;
        int changed=0;
        for(int i=0;i<511;++i)if(std::abs(i-255-median)>=level)changed+=histogram[i];
        previous_=image;
        const int score=1000*changed/count;
        hits_=score>=fraction?std::min(hits_+1,2):0;
        return {hits_>=2,score};
    }
};
// Session-local monotonic timestamps. A new burst is recorded only once;
// subsequent hits extend the same event until the quiet period has elapsed.
struct EventLatch {
    uint64_t lastSeen=0,until=0;
    bool active=false;
    bool update(uint64_t hit,uint64_t now,uint64_t holdMs) {
        if(active && now>=until)active=false;
        if(!hit || hit==lastSeen || hit>now || now-hit>3000)return false;
        lastSeen=hit;
        const bool start=!active;
        until=now+holdMs;active=true;
        return start;
    }
    void reset(){lastSeen=until=0;active=false;}
};
}
