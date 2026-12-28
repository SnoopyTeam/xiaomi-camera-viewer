#include "media/SdPlayer.h"
#include "media/DualSync.h"
#include "media/SdPrefetch.h"
#include <fstream>
#include <cassert>
#include <cstdio>
extern "C" {
#include <libavutil/frame.h>
}
using namespace xv;
namespace xv { int testDualSync() {
    assert(!dual::overlaps(90,10,100,110));
    assert(dual::overlaps(98,3,100,110));
    assert(!dual::overlaps(110,1,100,110));
    assert(!dual::visible(40,39) && !dual::visible(30,400));
    assert(dual::peerTimeMs(100500, 1000) == 101500);
    assert(dual::peerTimeMs(100500, -1000) == 99500);
    assert(!dual::overlapsMs(99,1,100000,104000));
    assert(dual::overlapsMs(99,1,99500,104000));
    assert(!dual::overlapsMs(104,1,99500,104000));
    assert(sd::shouldPrefetch(true,false,false,0,1,3));
    assert(!sd::shouldPrefetch(true,false,false,1,1,3));
    assert(!sd::shouldPrefetch(true,true,false,0,1,3));
    assert(!sd::shouldPrefetch(true,false,true,0,1,3));
    HWND w=CreateWindowW(L"STATIC",L"test",WS_POPUP,0,0,640,360,nullptr,nullptr,nullptr,nullptr);
    std::string err;
    D3D11Context gpu;
    if (!w || !gpu.initialize(w,err)) { printf("GPU: %s\n",err.c_str()); return 2; }
    SdPlayer p;
    p.gpu_=&gpu;
    p.camera_.model="chuangmi.camera.072ae2";
    assert(p.paired());
    p.camera_.connection="online";
    p.camera_.channel="0";
    assert(p.canPair() && p.paired());
    SdPlayer::nativeChoice=true;
    assert(!p.nativeDual()); // remote pairing is always downloaded files
    SdPlayer::nativeChoice=false;
    // Export independent cached originals; verify both contents and no overwrite.
    {
        const auto folder=std::filesystem::temp_directory_path() /
            ("xv-test-export-" + std::to_string(GetCurrentProcessId()));
        assert(std::filesystem::create_directory(folder));
        auto makeFile=[&](const char* name, int64_t start, const char* data) {
            auto f=std::make_shared<SdPlayer::OtherFile>();
            f->clip={start,4}; f->path=folder/name;
            std::ofstream out(f->path,std::ios::binary); out<<data; out.close();
            return f;
        };
        auto left=makeFile("l-source.tmp",100,"left-original");
        auto right=makeFile("r-source.tmp",99,"right-original");
        auto batch=std::make_shared<SdPlayer::PeerBatch>();
        batch->files={right,right};
        batch->loading=false;
        p.activePairFile_=left; p.activePairBatch_=batch;
        p.status_.state=SdState::Playing; p.status_.position=101;
        auto exports=p.currentPairJobs();
        assert(exports.size()==2 && exports[0].channel==0 && exports[1].channel==10);
        assert(exports[0].cached==left && exports[1].cached==right);
        assert(p.canSaveBoth());
        assert(p.saveOne(exports[0],folder) && p.saveOne(exports[1],folder));
        assert(p.saveOne(exports[0],folder));
        assert(std::filesystem::exists(left->path) && std::filesystem::exists(right->path));
        int leftCount=0,rightCount=0;
        for (const auto& entry:std::filesystem::directory_iterator(folder)) {
            if (entry.path().extension()!=".mp4") continue;
            std::ifstream in(entry.path(),std::ios::binary);
            std::string contents((std::istreambuf_iterator<char>(in)),{});
            in.close();
            if(contents=="left-original") ++leftCount;
            else if(contents=="right-original") ++rightCount;
            else assert(false);
            std::filesystem::remove(entry.path());
        }
        assert(leftCount==2 && rightCount==1);
        p.activePairFile_.reset(); p.activePairBatch_.reset();
        assert(!p.canSaveBoth());
        exports.clear(); batch.reset(); right.reset(); left.reset();
        assert(std::filesystem::remove(folder));
        p.status_ = SdPlayer::Status{};
        printf("independent export PASS\n");
    }
    p.camera_.channel="1";
    assert(!p.canPair() && !p.paired());
    p.camera_.model="chuangmi.camera.075ae1";
    p.camera_.channel="0";
    assert(!p.canPair());
    p.camera_.connection="local";
    p.camera_.model="chuangmi.camera.072ae2";
    assert(p.canPair() && p.paired());
    p.camera_.model="chuangmi.camera.075ae1";
    assert(p.paired());
    p.filePlaying_=true;
    p.status_.state=SdState::Playing;
    SdPlayer::FileJob job{"master.mp4",{100,4},0,1000};
    const bool shifted = GetEnvironmentVariableW(L"XV_TEST_OFFSET",nullptr,0)>0;
    if (shifted) job.peerOffsetMs = 500;
    const bool gap = GetEnvironmentVariableW(L"XV_TEST_GAP",nullptr,0)>0;
    for (int start : {99,103}) {
        if (gap && start==103) continue;
        auto f=std::make_shared<SdPlayer::OtherFile>();
        f->clip={start,4};
        f->path=std::filesystem::temp_directory_path() /
            ("xv-test-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(start)+".mp4");
        if (!std::filesystem::copy_file(job.path,f->path)) return 3;
        job.batch->files.push_back(f);
    }
    const bool late = GetEnvironmentVariableW(L"XV_TEST_DELAY",nullptr,0)>0;
    auto pending = job.batch->files;
    if (late) job.batch->files.clear();
    job.batch->loading = late;
    std::atomic<bool> done=false;
    std::thread run([&]{p.playFile(job);done=true;});
    int count=0, later=0, missing=0;
    bool paused=false;
    while(!done) {
        Sleep(5);
        {
            std::scoped_lock lock(p.frameMutex_);
            if (!p.pendingFrame_) continue;
            auto pts=p.pendingFrame_->pts;
            if (p.pendingOther_) {
                auto peer=p.pendingOther_->pts;
                const auto shift = shifted ? 5120 : 0;
                if (pts+shift>=30720) { assert(peer==pts+shift-30720); later++; }
                else assert(peer==pts+shift+10240);
                count++;
            } else missing++;
            av_frame_free(&p.pendingFrame_);
            av_frame_free(&p.pendingOther_);
        }
        if (late && missing==8 && job.batch->loading) {
            std::scoped_lock lock(job.batch->mutex);
            job.batch->files = pending;
            job.batch->loading = false;
        }
        if (!paused && count>4) {
            p.togglePause();
            Sleep(100);
            auto before=p.status().framesDecoded;
            Sleep(250);
            assert(p.status().state==SdState::Paused && before==p.status().framesDecoded);
            p.togglePause();
            paused=true;
        }
    }
    run.join();
    printf("matched=%d secondClip=%d missing=%d pause=%d position=%lld err=%s\n",count,later,missing,paused,p.status().position,p.status().error.c_str());
    p.invalidatePicture();
    return !((gap ? (count>=30 && missing>5 && later==0) : (count>=40 && later>5 && missing==(late?8:0))) && paused && p.status().position==103);
}

}
int main(){return xv::testDualSync();}
