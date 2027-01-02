#pragma once
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace xv::nvrTimeline {
struct Clip { std::filesystem::path relative; int64_t begin=0,end=0; };
constexpr int64_t maxAutomaticGapMs=2000;
struct Step {
    size_t index=0;
    int64_t offsetMs=0,gapMs=0;
    [[nodiscard]] bool continuous() const { return gapMs<=maxAutomaticGapMs; }
};

// A fixed, chronological snapshot of the finished segments of one account and
// lens. Overlapping intervals are never replayed on an automatic transition.
struct Playlist {
    std::filesystem::path root;
    std::string account;
    std::vector<Clip> clips;
    size_t current=0;
    int64_t startOffsetMs=0;
    bool automatic=true;
    int requestedDirection=0;
    [[nodiscard]] bool active() const {return !root.empty()&&current<clips.size();}
    [[nodiscard]] std::optional<Step> next() const {
        if(!active())return {};
        const auto& from=clips[current];
        for(size_t i=current+1;i<clips.size();++i){
            const auto& to=clips[i];
            if(to.end<=from.end||to.end<=to.begin)continue;
            return Step{i,std::max<int64_t>(0,from.end-to.begin),std::max<int64_t>(0,to.begin-from.end)};
        }
        return {};
    }
    [[nodiscard]] std::optional<Step> previous() const {
        if(!active()||current==0)return {};
        return Step{current-1,0,0};
    }
    [[nodiscard]] std::optional<Step> automaticStep(bool eof,bool failed,bool hold) const {
        if(!automatic||!eof||failed||hold)return {};
        const auto step=next();
        return step&&step->continuous()?step:std::nullopt;
    }
};
}
