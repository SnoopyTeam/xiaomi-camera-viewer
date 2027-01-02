#pragma once
#include "media/ContinuousRecording.h"
#include "media/RecordingLibrary.h"
#include <windows.h>
#include <atomic>
#include <map>
#include <optional>
#include <vector>

namespace xv::nvrStorage {
namespace fs=std::filesystem;
constexpr uint64_t ticksPerDay=86400ull*10000000;
constexpr size_t defaultLimit=150000;
inline uint64_t ticks(const FILETIME& time){return (uint64_t(time.dwHighDateTime)<<32)|time.dwLowDateTime;}
inline uint64_t nowTicks(){FILETIME time{};GetSystemTimeAsFileTime(&time);return ticks(time);}
inline std::string lensHash(std::string_view key){return std::format("{:016x}",nvr::hash(key));}
struct Stats {
    uint64_t bytes=0,recentBytes=0;
    size_t files=0,recentFiles=0,olderFiles=0;
    void add(uint64_t size,uint64_t modified,uint64_t now){
        bytes+=std::min(size,UINT64_MAX-bytes);++files;
        if(modified&&modified<=now&&now-modified<=ticksPerDay){
            recentBytes+=std::min(size,UINT64_MAX-recentBytes);++recentFiles;
        }else if(modified&&modified<now){++olderFiles;}
    }
    void merge(const Stats& s){
        bytes+=std::min(s.bytes,UINT64_MAX-bytes);recentBytes+=std::min(s.recentBytes,UINT64_MAX-recentBytes);
        files+=s.files;recentFiles+=s.recentFiles;olderFiles+=s.olderFiles;
    }
};
struct Result {
    std::map<std::string,Stats> lenses;
    Stats total;
    uint64_t free=0,capacity=0;
    bool diskKnown=false,limited=false,unavailable=false,cancelled=false;
    size_t skipped=0,visited=0;
    uint64_t observed=0;
    [[nodiscard]] bool complete()const{return !limited&&!unavailable&&!cancelled&&!skipped;}
};
struct FileEntry {
    fs::path relative;
    uint64_t bytes=0,modified=0;
    DWORD attributes=0;
};
inline uint64_t available(uint64_t free,int reserve){
    const auto minimum=uint64_t(nvr::reserve(reserve))*nvr::gib;
    return free>minimum?free-minimum:0;
}
inline std::optional<double> estimatedHours(const Result& r,int reserve){
    // Not a throughput measurement; only project the observed daily file volume.
    // Do not extrapolate a newly started recorder without any older history.
    if(!r.diskKnown||!r.complete()||!r.total.recentBytes||!r.total.olderFiles)return {};
    return 24.*double(available(r.free,reserve))/double(r.total.recentBytes);
}
inline bool dayName(std::wstring_view s){
    if(s.size()!=10||s[4]!=L'-'||s[7]!=L'-')return false;
    for(size_t i=0;i<s.size();++i)if(i!=4&&i!=7&&(s[i]<L'0'||s[i]>L'9'))return false;
    return true;
}
inline bool hourName(std::wstring_view s){
    return s.size()==2&&s[0]>=L'0'&&s[0]<=L'2'&&s[1]>=L'0'&&s[1]<=L'9'&&
        (s[0]!=L'2'||s[1]<=L'3');
}
inline std::optional<std::string> lensFromFolder(std::string_view name,std::string_view prefix){
    if(!name.starts_with(prefix)||name.size()<36||name.substr(33,3)!=" - ")return {};
    const auto lens=name.substr(17,16);
    for(char c:lens)if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return {};
    return std::string(lens);
}
inline Result scan(const fs::path& path,std::string_view account,const std::atomic_bool* cancel=nullptr,
                   size_t limit=defaultLimit,uint64_t now=nowTicks(),std::vector<FileEntry>* entries=nullptr){
    Result r;r.observed=now;
    const auto root=recordingLibrary::absoluteRoot(path);
    if(root.empty()||account.empty()){r.unavailable=true;return r;}
    auto stop=[&]{if(cancel&&cancel->load(std::memory_order_relaxed))r.cancelled=true;return r.cancelled||r.limited;};
    if(stop())return r;
    // Query the configured destination, or its nearest existing parent if the
    // first recording has not created the directory yet. Never create it here.
    auto p=root;
    while(!p.empty()&&!stop()){
        ULARGE_INTEGER free{},total{};
        if(GetDiskFreeSpaceExW(p.c_str(),&free,&total,nullptr)){
            r.diskKnown=true;r.free=free.QuadPart;r.capacity=total.QuadPart;break;
        }
        const auto error=GetLastError();if(error!=ERROR_FILE_NOT_FOUND&&error!=ERROR_PATH_NOT_FOUND)break;
        const auto parent=p.parent_path();if(parent==p)break;p=parent;
    }
    const auto base=root/nvr::folderName;
    const auto baseAttrs=GetFileAttributesW(base.c_str());
    if(baseAttrs==INVALID_FILE_ATTRIBUTES){
        const auto e=GetLastError();r.unavailable=e!=ERROR_PATH_NOT_FOUND&&e!=ERROR_FILE_NOT_FOUND;return r;
    }
    if(!(baseAttrs&FILE_ATTRIBUTE_DIRECTORY)||(baseAttrs&FILE_ATTRIBUTE_REPARSE_POINT)){r.unavailable=true;return r;}
    const auto prefix=std::format("{:016x}-",nvr::hash(account));
    auto directory=[&](const fs::path& dir){
        const auto attrs=GetFileAttributesW(dir.c_str());
        if(attrs==INVALID_FILE_ATTRIBUTES||(attrs&FILE_ATTRIBUTE_REPARSE_POINT)){++r.skipped;return false;}
        return (attrs&FILE_ATTRIBUTE_DIRECTORY)!=0;
    };
    auto each=[&](const fs::path& dir,auto&& visit){
        std::error_code ec;
        fs::directory_iterator it(dir,ec),end;
        for(;it!=end&&!ec&&!stop();it.increment(ec)){
            if(r.visited>=limit){r.limited=true;break;}++r.visited;
            visit(it->path());
        }
        if(ec)r.unavailable=true;
    };
    each(base,[&](const fs::path& camera){
        const auto lens=lensFromFolder(recordingLibrary::utf8(camera.filename()),prefix);
        if(!lens||!directory(camera))return;
        each(camera,[&](const fs::path& date){
            if(!dayName(date.filename().native())||!directory(date))return;
            each(date,[&](const fs::path& hour){
                if(!hourName(hour.filename().native())||!directory(hour))return;
                each(hour,[&](const fs::path& file){
                    if(!file.filename().native().starts_with(L"continuous-")||recordingLibrary::kindOf(file)!=recordingLibrary::Kind::Mkv)return;
                    WIN32_FILE_ATTRIBUTE_DATA data{};
                    if(!GetFileAttributesExW(file.c_str(),GetFileExInfoStandard,&data)||(data.dwFileAttributes&
                        (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DEVICE))){++r.skipped;return;}
                    const auto size=(uint64_t(data.nFileSizeHigh)<<32)|data.nFileSizeLow;
                    const auto modified=ticks(data.ftLastWriteTime);
                    r.lenses[*lens].add(size,modified,now);r.total.add(size,modified,now);
                    if(entries)entries->push_back({file.lexically_relative(root),size,modified,data.dwFileAttributes});
                });
            });
        });
    });
    return r;
}
}
