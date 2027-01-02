#pragma once
#include "media/MatroskaMuxer.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <vector>
#include <mutex>
#include <string>
#include <filesystem>

namespace xv::eventRecording {
using Clock=std::chrono::steady_clock;
inline constexpr size_t maxBytes=16ull*1024*1024;
inline constexpr int maxSeconds=30;
struct Packet {
    Clock::time_point arrived;
    bool video=false,keyframe=false,opening=false;
    int codec=0,rate=0,width=0,height=0;
    int64_t pts=0;
    std::vector<uint8_t> data;
};
// Per-lens memory-only ring. Retains the preceding suitable keyframe when
// possible; a strict byte limit takes priority over the requested duration.
class Preroll {
    std::deque<Packet> packets_;
    size_t bytes_=0;
    size_t limit_=maxBytes;
    void drop(){bytes_-=packets_.front().data.size();packets_.pop_front();}
    void align(){while(!packets_.empty()&&!(packets_.front().video&&packets_.front().opening))drop();}
public:
    explicit Preroll(size_t limit=maxBytes):limit_(limit){}
    void clear(){packets_.clear();bytes_=0;}
    size_t bytes() const{return bytes_;}
    const std::deque<Packet>& packets() const{return packets_;}
    void trim(Clock::time_point now,int seconds){
        if(seconds<=0){clear();return;}
        const auto cutoff=now-std::chrono::seconds(std::clamp(seconds,1,maxSeconds));
        const auto oldest=cutoff-std::chrono::seconds(5);
        // Keep the most recent opening keyframe at or before the requested window.
        size_t keep=0,idx=0;
        for(auto& p:packets_){
            if(p.arrived>cutoff)break;
            if(p.video&&p.opening)keep=idx;
            ++idx;
        }
        while(keep-- >0)drop();
        while(!packets_.empty()&&packets_.front().arrived<oldest)drop();
        align();
    }
    void push(const uint8_t* data,size_t size,bool video,bool key,int codec,int rate,int width,int height,
              int64_t pts,Clock::time_point arrived,int seconds){
        if(seconds<=0){clear();return;}
        if(!data||!size||size>limit_){clear();return;}
        trim(arrived,seconds);
        bool opening=false;
        if(video){
            // A format switch cannot share the same Matroska track.
            if(!packets_.empty()){
                const auto& first=packets_.front();
                if(first.codec!=codec||first.width!=width||first.height!=height)clear();
            }
            opening=key&&width>0&&height>0&&!videoParameterSets(data,size,codec).empty();
        }
        if(packets_.empty()&&!(video&&opening))return;
        while(!packets_.empty()&&(bytes_+size>limit_||packets_.size()>=16000))drop();
        align();
        if(packets_.empty()&&!(video&&opening))return;
        try{
            Packet packet{arrived,video,key,opening,codec,rate,width,height,pts,{data,data+size}};
            packets_.push_back(std::move(packet));bytes_+=size;
        }catch(...){clear();}
    }
};
// Only files actually closed by a reader in event mode enter the completion
// mailbox. The account scope is local and is not included in the filename.
struct Completion {
    std::string account;
    uint64_t event=0;
    std::filesystem::path path;
    int64_t durationMs=0;
};
inline std::mutex completionMutex;
inline std::deque<Completion> completed;
inline void report(Completion value){
    try{
        std::scoped_lock lock(completionMutex);
        if(completed.size()>=2048)completed.pop_front();
        completed.push_back(std::move(value));
    }catch(...){}
}
inline std::deque<Completion> take(const std::string& account){
    std::deque<Completion> result;
    std::scoped_lock lock(completionMutex);
    for(auto it=completed.begin();it!=completed.end();){
        if(it->account==account){result.push_back(std::move(*it));it=completed.erase(it);}
        else ++it;
    }
    return result;
}
}
