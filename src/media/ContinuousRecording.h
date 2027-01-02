#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <ctime>
namespace xv::nvr {
inline constexpr wchar_t folderName[]=L"Continuous Recordings";
inline constexpr uint64_t gib=1024ull*1024*1024;
inline constexpr int defaultMinutes=15,defaultReserve=5;
constexpr int minutes(int value){return std::clamp(value,1,60);}
constexpr int reserve(int value){return std::clamp(value,1,9999);}
constexpr bool spaceOkay(bool known,uint64_t free,int threshold,bool paused=false){
    return known&&free >= (uint64_t(reserve(threshold))+(paused?1:0))*gib;
}
inline uint64_t hash(std::string_view input){
    uint64_t result=14695981039346656037ull;
    for(unsigned char c:input){result^=c;result*=1099511628211ull;}
    return result;
}
inline std::filesystem::path lensDirectory(const std::filesystem::path& base,std::string_view account,
                                          std::string_view id,std::string label){
    for(char& c:label)if(static_cast<unsigned char>(c)<32||std::string_view("<>:\"/\\|?*").find(c)!=std::string_view::npos)c='-';
    if(label.size()>64){size_t n=64;while(n>0&&(static_cast<unsigned char>(label[n])&0xc0)==0x80)--n;label.resize(n);}
    while(!label.empty()&&(label.back()=='.'||label.back()==' '))label.pop_back();
    return base/folderName/std::filesystem::u8path(std::format("{:016x}-{:016x} - {}",hash(account),hash(id),label));
}
inline std::filesystem::path hourDirectory(const std::filesystem::path& camera,int year,int month,int day,int hour){
    return camera/std::filesystem::u8path(std::format("{:04}-{:02}-{:02}",year,month,day))/
        std::filesystem::u8path(std::format("{:02}",hour));
}
inline std::filesystem::path hourDirectory(const std::filesystem::path& camera,std::chrono::system_clock::time_point stamp){
    const auto value=std::chrono::system_clock::to_time_t(stamp);std::tm local{};
    if(localtime_s(&local,&value)!=0)gmtime_s(&local,&value);
    return hourDirectory(camera,local.tm_year+1900,local.tm_mon+1,local.tm_mday,local.tm_hour);
}
}