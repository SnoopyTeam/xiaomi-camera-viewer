#include "media/SdPlayer.h"
#include "media/DualSync.h"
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
    HWND w=CreateWindowW(L"STATIC",L"test",WS_POPUP,0,0,640,360,nullptr,nullptr,nullptr,nullptr);
    std::string err;
    D3D11Context gpu;
    if (!w || !gpu.initialize(w,err)) { printf("GPU: %s\n",err.c_str()); return 2; }
    SdPlayer p;
    p.gpu_=&gpu;
    p.camera_.model="chuangmi.camera.072ae2";
    assert(p.paired());
    p.camera_.model="chuangmi.camera.075ae1";
    assert(p.paired());
    p.filePlaying_=true;
    p.status_.state=SdState::Playing;
    SdPlayer::FileJob job{"master.mp4",{100,4},0,1000};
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
                if (pts>=30720) { assert(peer==pts-30720); later++; }
                else assert(peer==pts+10240);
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
