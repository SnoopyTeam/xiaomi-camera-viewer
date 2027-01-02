#pragma once
#include "media/NvrStorage.h"
#include "media/EventRetention.h"
#include "media/RecordingPreview.h"

namespace xv::nvrRetention {
namespace fs=std::filesystem;
constexpr uint64_t graceTicks=3600ull*10000000;
constexpr size_t batchLimit=50;
struct Policy {
    int days=0,limitGiB=0;
    [[nodiscard]] bool active()const{return days>0||limitGiB>0;}
    bool operator==(const Policy&)const=default;
};
inline Policy clamp(Policy p){p.days=std::clamp(p.days,0,3650);p.limitGiB=std::clamp(p.limitGiB,0,9999);return p;}
inline bool fixedRoot(const fs::path& path){
    if(path.empty()||!path.is_absolute()||GetDriveTypeW(path.root_path().c_str())!=DRIVE_FIXED)return false;
    auto p=path;
    while(!p.empty()){
        const auto a=GetFileAttributesW(p.c_str());
        if(a==INVALID_FILE_ATTRIBUTES||!(a&FILE_ATTRIBUTE_DIRECTORY)||(a&FILE_ATTRIBUTE_REPARSE_POINT))return false;
        auto parent=p.parent_path();if(parent==p)break;p=std::move(parent);
    }
    return true;
}
inline bool filename(std::wstring_view name){
    if(!name.starts_with(L"continuous-")||!name.ends_with(L".mkv"))return false;
    const auto sep=name.rfind(L" - ");if(sep==std::wstring_view::npos)return false;
    const auto numbers=name.substr(sep+3,name.size()-sep-7);
    const auto split=numbers.find(L'-');if(split==0||split==std::wstring_view::npos||split+1==numbers.size())return false;
    for(size_t i=0;i<numbers.size();++i)if(i!=split&&(numbers[i]<L'0'||numbers[i]>L'9'))return false;
    return true;
}
inline bool scoped(const fs::path& relative,std::string_view account){
    if(account.empty()||relative.empty()||relative.has_root_path())return false;
    std::vector<fs::path> parts;
    for(const auto& part:relative){if(part==L"."||part==L".."||part.native().find(L':')!=std::wstring::npos)return false;parts.push_back(part);}
    if(parts.size()!=5||parts[0]!=nvr::folderName)return false;
    const auto prefix=std::format("{:016x}-",nvr::hash(account));
    return nvrStorage::lensFromFolder(recordingLibrary::utf8(parts[1]),prefix).has_value()&&
        nvrStorage::dayName(parts[2].native())&&nvrStorage::hourName(parts[3].native())&&filename(parts[4].native());
}
// Holding every directory without delete sharing prevents rename/replacement
// while operating on the final local file; refuse reparse points at every level.
struct Handles {
    std::vector<HANDLE> values;
    ~Handles(){for(auto it=values.rbegin();it!=values.rend();++it)CloseHandle(*it);}
    bool lockParents(const fs::path& file){
        std::vector<fs::path> parents;auto p=file.parent_path();
        if(!fixedRoot(p))return false;
        while(!p.empty()){parents.push_back(p);auto next=p.parent_path();if(next==p)break;p=std::move(next);}
        for(auto it=parents.rbegin();it!=parents.rend();++it){
            HANDLE h=CreateFileW(it->c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if(h==INVALID_HANDLE_VALUE)return false;values.push_back(h);
            BY_HANDLE_FILE_INFORMATION info{};
            if(!GetFileInformationByHandle(h,&info)||!(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)||
                (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT))return false;
        }
        return true;
    }
};
inline bool oldEnough(uint64_t modified,uint64_t now){return modified&&modified<=now&&now-modified>=graceTicks;}
inline bool due(uint64_t modified,uint64_t now,Policy p,uint64_t remaining){
    return eventRecording::olderThan(modified,now,p.days)||(p.limitGiB>0&&remaining>uint64_t(p.limitGiB)*nvr::gib);
}
inline bool finalPathMatches(HANDLE handle,const fs::path& file){
    const auto needed=GetFinalPathNameByHandleW(handle,nullptr,0,FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
    if(!needed||needed>32768)return false;
    std::wstring name(needed,L'\0');
    const auto written=GetFinalPathNameByHandleW(handle,name.data(),needed,FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
    if(!written||written>=needed)return false;name.resize(written);
    const auto expected=L"\\\\?\\"+file.native();
    return _wcsicmp(name.c_str(),expected.c_str())==0;
}
struct Candidate {fs::path relative;eventRecording::Identity identity;};
struct Plan {
    std::vector<Candidate> files;
    uint64_t total=0,bytes=0;
    size_t protectedCount=0,skipped=0;
    bool safe=false,more=false,aboveLimit=false;
};
inline Plan plan(const fs::path& path,std::string_view account,Policy policy,const std::atomic_bool* cancel=nullptr,
                 uint64_t now=nvrStorage::nowTicks()){
    Plan p;policy=clamp(policy);
    const auto root=recordingLibrary::absoluteRoot(path);
    if(!fixedRoot(root)||account.empty())return p;
    std::vector<nvrStorage::FileEntry> entries;
    const auto listing=nvrStorage::scan(root,account,cancel,nvrStorage::defaultLimit,now,&entries);
    p.total=listing.total.bytes;
    if(!listing.complete())return p;
    p.safe=true;
    const auto limit=uint64_t(policy.limitGiB)*nvr::gib;
    auto remaining=p.total;
    std::sort(entries.begin(),entries.end(),[](const auto& a,const auto& b){return a.modified!=b.modified?a.modified<b.modified:a.relative<b.relative;});
    for(const auto& entry:entries){
        if(cancel&&cancel->load(std::memory_order_relaxed)){p.safe=false;p.files.clear();p.bytes=0;return p;}
        if(entry.attributes&FILE_ATTRIBUTE_READONLY){++p.protectedCount;continue;}
        if(!due(entry.modified,now,policy,remaining))continue;
        if(!oldEnough(entry.modified,now)||!scoped(entry.relative,account)){++p.skipped;continue;}
        if(p.files.size()>=batchLimit){p.more=true;continue;}
        const auto file=recordingLibrary::resolve(root,entry.relative);
        if(file.empty()||!fixedRoot(file.parent_path())){++p.skipped;continue;}
        const auto before=eventRecording::identify(file);
        if(!before||before->size!=entry.bytes||before->modified!=entry.modified){++p.skipped;continue;}
        // Verify a complete viewer-generated recording header, not just its name.
        const auto interval=recordingPreview::interval(root,entry.relative,cancel);
        const auto after=eventRecording::identify(file);
        if(interval.startUtcMs<0||interval.durationMs<=0||!after||!eventRecording::same(*before,*after)){++p.skipped;continue;}
        p.files.push_back({entry.relative,*after});p.bytes+=std::min(after->size,UINT64_MAX-p.bytes);
        remaining-=std::min(remaining,after->size);
    }
    p.aboveLimit=limit&&remaining>limit;
    if(cancel&&cancel->load(std::memory_order_relaxed)){p.safe=false;p.files.clear();p.bytes=0;}
    return p;
}
// Single-file operation. Always re-evaluate scope, identity, read-only status
// and age under an exclusive handle. Never delete an open file or hard link.
inline bool retire(const fs::path& path,std::string_view account,const Candidate& candidate,uint64_t now=nvrStorage::nowTicks()){
    if(!oldEnough(candidate.identity.modified,now)||!scoped(candidate.relative,account))return false;
    const auto root=recordingLibrary::absoluteRoot(path),file=recordingLibrary::resolve(root,candidate.relative);
    if(file.empty()||file!=candidate.identity.path)return false;
    Handles locks;if(!locks.lockParents(file))return false;
    const auto handle=CreateFileW(file.c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(handle==INVALID_HANDLE_VALUE)return false;locks.values.push_back(handle);
    BY_HANDLE_FILE_INFORMATION info{};const auto current=eventRecording::identify(handle,file);
    if(!current||!finalPathMatches(handle,file)||!eventRecording::same(*current,candidate.identity)||!GetFileInformationByHandle(handle,&info)||
        (info.dwFileAttributes&(FILE_ATTRIBUTE_READONLY|FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DEVICE))||info.nNumberOfLinks!=1)return false;
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(handle,FileDispositionInfo,&disposition,sizeof(disposition))!=0;
}
inline std::optional<bool> protectedFile(const fs::path& root,std::string_view account,const fs::path& relative){
    if(!scoped(relative,account)||!fixedRoot(recordingLibrary::absoluteRoot(root)))return {};
    const auto file=recordingLibrary::resolve(root,relative);if(file.empty()||!fixedRoot(file.parent_path()))return {};
    const auto a=GetFileAttributesW(file.c_str());if(a==INVALID_FILE_ATTRIBUTES||(a&FILE_ATTRIBUTE_REPARSE_POINT))return {};
    return (a&FILE_ATTRIBUTE_READONLY)!=0;
}
inline bool protect(const fs::path& root,std::string_view account,const fs::path& relative,bool enable){
    if(!scoped(relative,account))return false;
    const auto file=recordingLibrary::resolve(root,relative);if(file.empty())return false;
    Handles locks;if(!locks.lockParents(file))return false;
    const auto handle=CreateFileW(file.c_str(),FILE_READ_ATTRIBUTES|FILE_WRITE_ATTRIBUTES,0,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(handle==INVALID_HANDLE_VALUE)return false;locks.values.push_back(handle);
    BY_HANDLE_FILE_INFORMATION info{};
    if(!finalPathMatches(handle,file)||!GetFileInformationByHandle(handle,&info)||info.nNumberOfLinks!=1||(info.dwFileAttributes&
        (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DEVICE)))return false;
    auto attrs=info.dwFileAttributes;
    if(enable){attrs=(attrs&~FILE_ATTRIBUTE_NORMAL)|FILE_ATTRIBUTE_READONLY;}else{attrs&=~FILE_ATTRIBUTE_READONLY;if(!attrs)attrs=FILE_ATTRIBUTE_NORMAL;}
    FILE_BASIC_INFO basic{};basic.FileAttributes=attrs;
    return SetFileInformationByHandle(handle,FileBasicInfo,&basic,sizeof(basic))!=0;
}
}
