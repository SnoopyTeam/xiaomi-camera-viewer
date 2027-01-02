#pragma once
#include "media/ContinuousRecording.h"
#include "media/NvrPlaylist.h"
#include "media/RecordingLibrary.h"
#include "media/RecordingPreview.h"
#include <windows.h>
#include <array>
#include <optional>
#include <vector>

namespace xv::nvrTimeline {
namespace fs=std::filesystem;
using namespace std::chrono;
struct Day {
    std::string date, previous;
    int64_t begin=0,end=0;
};
inline std::string dateText(year_month_day d) {
    return std::format("{:04}-{:02}-{:02}",int(d.year()),unsigned(d.month()),unsigned(d.day()));
}
inline std::optional<int64_t> midnight(year_month_day d) {
    std::tm t{};
    t.tm_year=int(d.year())-1900;t.tm_mon=int(unsigned(d.month()))-1;t.tm_mday=int(unsigned(d.day()));t.tm_isdst=-1;
    const auto value=std::mktime(&t);
    if(value<0)return {};
    return int64_t(value)*1000;
}
inline std::optional<Day> parseDay(std::string_view s) {
    if(s.size()!=10||s[4]!='-'||s[7]!='-')return {};
    for(size_t i=0;i<s.size();++i)if(i!=4&&i!=7&&(s[i]<'0'||s[i]>'9'))return {};
    auto number=[&](size_t p,size_t n){int v=0;while(n--)v=v*10+s[p++]-'0';return v;};
    const year_month_day d{year{number(0,4)},month{unsigned(number(5,2))},day{unsigned(number(8,2))}};
    if(!d.ok()||int(d.year())<1971||int(d.year())>9998)return {};
    const auto next=year_month_day{sys_days{d}+days{1}};
    const auto first=midnight(d),last=midnight(next);
    if(!first||!last||*last<=*first)return {};
    return Day{std::string(s),dateText(year_month_day{sys_days{d}-days{1}}),*first,*last};
}
inline std::string localTime(int64_t ms,bool full=false) {
    auto t=static_cast<time_t>(ms/1000);std::tm local{};
    if(localtime_s(&local,&t))return "--";
    return full?std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}",local.tm_year+1900,local.tm_mon+1,local.tm_mday,local.tm_hour,local.tm_min,local.tm_sec):
        std::format("{:02}:{:02}:{:02}",local.tm_hour,local.tm_min,local.tm_sec);
}
inline std::string today() {
    return localTime(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count(),true).substr(0,10);
}
inline std::optional<int64_t> timeAt(const Day& d,std::string_view text,int64_t cursorTime) {
    if(text.size()!=8||text[2]!=':'||text[5]!=':')return {};
    for(size_t i=0;i<8;++i)if(i!=2&&i!=5&&(text[i]<'0'||text[i]>'9'))return {};
    const int h=(text[0]-'0')*10+text[1]-'0',m=(text[3]-'0')*10+text[4]-'0',s=(text[6]-'0')*10+text[7]-'0';
    if(h>23||m>59||s>59)return {};
    // Repeated hours on a daylight-saving transition: choose the occurrence nearest the cursor.
    std::optional<int64_t> chosen;
    for(int64_t hour=d.begin;hour<d.end;hour+=3600000){
        const auto candidate=hour+(m*60+s)*1000ll;
        if(candidate<d.end&&localTime(candidate)==text&&(!chosen||std::abs(candidate-cursorTime)<std::abs(*chosen-cursorTime)))chosen=candidate;
    }
    return chosen;
}

struct Result {
    Day day;
    std::vector<Clip> clips;
    size_t skipped=0;
    bool limited=false,unavailable=false;
};
inline bool overlaps(const Clip& c,const Day& d){return c.begin<d.end&&c.end>d.begin;}
inline const Clip* at(const Result& r,int64_t t) {
    if(t<r.day.begin||t>=r.day.end)return nullptr;
    const Clip* chosen=nullptr;
    for(const auto& c:r.clips)if(c.begin<=t&&t<c.end&&(!chosen||c.begin>chosen->begin))chosen=&c;
    return chosen;
}
inline bool ordinaryDir(const fs::path& p) {
    const auto a=GetFileAttributesW(p.c_str());
    return a!=INVALID_FILE_ATTRIBUTES&&(a&FILE_ATTRIBUTE_DIRECTORY)&&!(a&FILE_ATTRIBUTE_REPARSE_POINT);
}
inline Result scan(const fs::path& root,std::string_view account,std::string_view lens,
                   Day day,const std::vector<fs::path>& active,const std::atomic_bool* cancel=nullptr) {
    Result r;r.day=std::move(day);
    if(account.empty()||lens.empty())return r;
    const auto stop=[&]{return cancel&&cancel->load(std::memory_order_relaxed);};
    const auto origin=recordingLibrary::absoluteRoot(root),base=origin/nvr::folderName;
    if(!ordinaryDir(base))return r;
    const auto prefix=std::format("{:016x}-{:016x} - ",nvr::hash(account),nvr::hash(lens));
    constexpr auto options=fs::directory_options::skip_permission_denied;
    size_t visited=0,files=0;
    auto bounded=[&]{if(++visited>20000||files>=4096){r.limited=true;return false;}return !stop();};
    std::error_code ec;
    for(fs::directory_iterator cam(base,options,ec),end;cam!=end&&!ec&&bounded();cam.increment(ec)){
        const auto camera=cam->path();
        if(!recordingLibrary::utf8(camera.filename()).starts_with(prefix)||!ordinaryDir(camera))continue;
        for(const auto& date:{r.day.previous,r.day.date}){
            const auto directory=camera/fs::u8path(date);
            if(!ordinaryDir(directory))continue;
            for(int hour=0;hour<24&&!stop()&&!r.limited;++hour){
                const auto folder=directory/fs::u8path(std::format("{:02}",hour));
                if(!ordinaryDir(folder))continue;
                std::error_code fileErr;
                for(fs::directory_iterator it(folder,options,fileErr),last;it!=last&&!fileErr&&bounded();it.increment(fileErr)){
                    const auto file=it->path();
                    if(!recordingLibrary::utf8(file.filename()).starts_with("continuous-")||
                       recordingLibrary::kindOf(file)!=recordingLibrary::Kind::Mkv)continue;
                    ++files;
                    if(std::any_of(active.begin(),active.end(),[&](const auto& a){return _wcsicmp(a.c_str(),file.c_str())==0;})) {++r.skipped;continue;}
                    const auto relative=file.lexically_relative(origin);
                    const auto m=recordingPreview::interval(root,relative,cancel);
                    if(m.startUtcMs<0||m.durationMs<=0||m.durationMs>48ll*3600000||
                       m.startUtcMs>253402300800000ll-m.durationMs){++r.skipped;continue;}
                    Clip c{relative,m.startUtcMs,m.startUtcMs+m.durationMs};
                    if(overlaps(c,r.day))r.clips.push_back(std::move(c));
                }
                if(fileErr)r.unavailable=true;
            }
        }
        if(stop()||r.limited)break;
    }
    if(ec)r.unavailable=true;
    std::sort(r.clips.begin(),r.clips.end(),[](const auto& a,const auto& b){return a.begin!=b.begin?a.begin<b.begin:a.relative<b.relative;});
    return r;
}
}
