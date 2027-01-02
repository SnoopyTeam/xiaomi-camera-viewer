#include "media/RecordingLibrary.h"
#include <windows.h>
#include <cassert>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <format>

using namespace xv::recordingLibrary;
namespace fs=std::filesystem;
static void make(const fs::path& path, size_t bytes, int hour) {
    std::ofstream out(path,std::ios::binary);
    out << std::string(bytes, 'x');
    out.close();
    assert(out.good());
    SYSTEMTIME time{}; time.wYear=2027; time.wMonth=1; time.wDay=1; time.wHour=static_cast<WORD>(hour);
    FILETIME ft{}; assert(SystemTimeToFileTime(&time,&ft));
    HANDLE file=CreateFileW(path.c_str(),FILE_WRITE_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,
        nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    assert(file!=INVALID_HANDLE_VALUE);
    assert(SetFileTime(file,nullptr,nullptr,&ft)); CloseHandle(file);
}
int main(int argc,char** argv) {
    assert(argc==2);
    const auto base=absoluteRoot(fs::path(argv[1]));
    const auto root=base/std::format(L"fixture-{}-{}",GetCurrentProcessId(),GetTickCount64());
    const auto outside=base/std::format(L"outside-{}-{}",GetCurrentProcessId(),GetTickCount64());
    fs::create_directories(root/L"All cameras");
    fs::create_directories(root/L"Snapshots"/L"2027-01-01");
    fs::create_directories(outside);
    make(root/L"All cameras"/L"Camara ÁTICO.MKV",10,10);
    make(root/L"All cameras"/L"Camara lens 2.mkv",80,11);
    make(root/L"card.MP4",30,12);
    make(root/L"Snapshots"/L"2027-01-01"/L"frame.PNG",6,13);
    make(root/L"zero.mkv",0,9);
    make(root/L"ignore.mkv.exe",4,14);
    make(root/L"incomplete.part",4,14);
    make(outside/L"not-mine.mkv",9,14);
    // Reparse points may be unavailable on Windows without Developer Mode.
    const bool symlink=CreateSymbolicLinkW((root/L"outside link").c_str(),outside.c_str(),
        SYMBOLIC_LINK_FLAG_DIRECTORY|SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)!=0;
    const bool filelink=CreateSymbolicLinkW((root/L"outside.mkv").c_str(),(outside/L"not-mine.mkv").c_str(),
        SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)!=0;

    const auto listing=scan(root);
    assert(listing.status==ScanStatus::Ready && !listing.limited && listing.entries.size()==5);
    assert(listing.videoBytes==120 && listing.pngBytes==6);
    assert(!listing.diskKnown || listing.diskFree<=listing.diskTotal);
    assert(kindOf(L"UPPER.MP4")==Kind::Mp4 && kindOf(L"foo.mkv.exe")==Kind::Any);
    auto newest=filter(listing,{});
    assert(newest.size()==5 && listing.entries[newest[0]].kind==Kind::Png);
    Filter order{}; order.order=Order::Oldest;
    auto oldest=filter(listing,order);
    assert(listing.entries[oldest.front()].bytes==0);
    order.order=Order::Largest;
    auto largest=filter(listing,order);
    assert(listing.entries[largest.front()].bytes==80);
    Filter kind{}; kind.kind=Kind::Mkv;
    auto mkv=filter(listing,kind);
    assert(mkv.size()==3);
    kind.query="ático"; auto accented=filter(listing,kind);
    assert(accented.size()==1 && listing.entries[accented.front()].bytes==10);
    kind.query="ALL CAMERAS"; auto folder=filter(listing,kind);
    assert(folder.size()==2);
    kind.query="not-mine"; assert(filter(listing,kind).empty());
    kind.query.clear(); kind.date=listing.entries[mkv.front()].modified.substr(0,10);
    assert(!filter(listing,kind).empty());
    kind.date="1900-"; assert(filter(listing,kind).empty());

    for (const auto& entry : listing.entries) {
        const auto resolved=resolve(root,entry.relative);
        assert(!resolved.empty() && fs::file_size(resolved)==entry.bytes);
    }
    assert(resolve(root,L"..\\not-mine.mkv").empty());
    assert(resolve(root,outside/L"not-mine.mkv").empty());
    assert(resolve(root,L"missing.mkv").empty());
    assert(resolve(root,L"ignore.mkv.exe").empty());
    assert(resolve(root,L"All cameras\\..\\card.MP4").empty());
    if(symlink) assert(resolve(root,L"outside link\\not-mine.mkv").empty());
    if(filelink) assert(resolve(root,L"outside.mkv").empty());

    std::atomic_bool cancelled{true};
    assert(scan(root,&cancelled).status==ScanStatus::Cancelled);
    assert(scan(root/L"missing").status==ScanStatus::Missing);
    assert(scan(root/L"card.MP4").status==ScanStatus::Unavailable);
    const auto limited=scan(root,nullptr,Limits{50000,1,12});
    assert(limited.limited && limited.entries.size()==1);
    auto shallow=scan(root,nullptr,Limits{50000,20000,0});
    assert(shallow.limited && shallow.entries.size()==2);
    assert(fs::exists(root/L"ignore.mkv.exe") && fs::exists(outside/L"not-mine.mkv"));
    std::cout << "Library: nested MKV/MP4/PNG, Unicode query, modified date, size and time ordering, cancellation, limits, path validation.\n";
    std::cout << "Symlink checks: " << symlink << " directory, " << filelink << " file (if permissions allow).\nPASS\n";
}
