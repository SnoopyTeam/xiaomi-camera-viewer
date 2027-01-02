#pragma once
#include <windows.h>
#include <filesystem>
#include <string>
#include <vector>
#include <optional>
#include <cstdint>
#include <atomic>
#include <memory>

namespace xv::eventRecording {
inline constexpr wchar_t folderName[]=L"Motion Recordings R54";
inline std::filesystem::path root(const std::filesystem::path& base){return base/folderName;}
inline uint64_t ticks(FILETIME t){return (uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime;}
inline uint64_t utcNow(){FILETIME t{};GetSystemTimeAsFileTime(&t);return ticks(t);}
inline bool olderThan(uint64_t modified,uint64_t now,int days){
    return days>0&&days<=3650&&modified<=now&&now-modified>=uint64_t(days)*86400*10000000;
}
struct Identity {
    std::filesystem::path path;
    uint64_t size=0,modified=0,index=0;
    uint32_t volume=0;
};
inline bool same(const Identity& a,const Identity& b){
    return a.size==b.size&&a.modified==b.modified&&a.index==b.index&&a.volume==b.volume;
}
inline std::optional<Identity> identify(HANDLE handle,const std::filesystem::path& path){
    BY_HANDLE_FILE_INFORMATION info{};
    if(!GetFileInformationByHandle(handle,&info)||(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))return {};
    return Identity{path,(uint64_t(info.nFileSizeHigh)<<32)|info.nFileSizeLow,ticks(info.ftLastWriteTime),
        (uint64_t(info.nFileIndexHigh)<<32)|info.nFileIndexLow,info.dwVolumeSerialNumber};
}
inline std::optional<Identity> identify(const std::filesystem::path& path){
    HANDLE handle=CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(handle==INVALID_HANDLE_VALUE)return {};
    auto id=identify(handle,path);CloseHandle(handle);return id;
}
// Never traverse a symlink/junction or a network volume for automatic deletion.
// The exact handle is later compared to the identity saved when it was closed.
inline bool eligiblePath(const std::filesystem::path& base,const std::filesystem::path& path){
    try{
        if(base.empty()||path.empty())return false;
        const auto allowed=std::filesystem::absolute(root(base)).lexically_normal();
        const auto candidate=std::filesystem::absolute(path).lexically_normal();
        if(GetDriveTypeW(allowed.root_path().c_str())!=DRIVE_FIXED)return false;
        const auto relative=candidate.lexically_relative(allowed);
        if(relative.empty()||relative.is_absolute())return false;
        size_t components=0;
        for(const auto& item:relative){if(item==L".."||item==L".")return false;++components;}
        if(components!=3||candidate.extension()!=L".mkv"||!candidate.filename().native().starts_with(L"event-"))return false;
        // Check the full path, including the configured storage directory.
        auto p=candidate;
        while(!p.empty()){
            const DWORD a=GetFileAttributesW(p.c_str());
            if(a==INVALID_FILE_ATTRIBUTES||(a&FILE_ATTRIBUTE_REPARSE_POINT))return false;
            auto parent=p.parent_path();if(parent==p)break;p=parent;
        }
        return true;
    }catch(...){return false;}
}
enum class DeleteResult { Deleted, Skipped, Failed };
inline DeleteResult retire(const std::filesystem::path& base,const Identity& saved,int days,uint64_t now){
    if(!olderThan(saved.modified,now,days)||!eligiblePath(base,saved.path))return DeleteResult::Skipped;
    // Open with DELETE and no write/delete sharing: never delete an open
    // recording or an object reached through a reparse point.
    HANDLE handle=CreateFileW(saved.path.c_str(),DELETE|FILE_READ_ATTRIBUTES,FILE_SHARE_READ,
        nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(handle==INVALID_HANDLE_VALUE)return DeleteResult::Failed;
    auto current=identify(handle,saved.path);
    if(!current||!same(*current,saved)){
        CloseHandle(handle);return DeleteResult::Skipped;
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    const bool ok=SetFileInformationByHandle(handle,FileDispositionInfo,&disposition,sizeof(disposition))!=0;
    CloseHandle(handle);
    return ok?DeleteResult::Deleted:DeleteResult::Failed;
}
}
