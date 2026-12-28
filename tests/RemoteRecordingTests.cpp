#include "media/RecordingPolicy.h"
#include "media/Recorder.h"
#include "media/GlobalRecorder.h"
#include "media/Voice.h"
#include "xmbridge.h"
#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
#include <vector>

using namespace xv;

static std::vector<uint8_t> keyframe(const char* path) {
    std::ifstream in(path,std::ios::binary);
    assert(in.good());
    return {std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>()};
}

int main() {
    using namespace recording;
    static_assert(!audioAllowed("cs2-relay",true,false));
    static_assert(audioAllowed("cs2-relay",false,true));
    static_assert(!audioAllowed("cs2-udp",false,true));
    static_assert(audioAllowed("cs2-tcp",true,false));
    static_assert(audioOwnerScore("cs2-relay",true,false,true,true)==-1);
    static_assert(audioOwnerScore("cs2-relay",false,true,true,false)>
                  audioOwnerScore("cs2-relay",false,true,false,true));
    static_assert(audioOwnerScore("cs2-relay",false,true,true,true)>
                  audioOwnerScore("cs2-relay",false,true,true,false));
    static_assert(!canStartRemoteRecording(true,true,false));
    static_assert(!canStartRemoteRecording(false,false,false));
    static_assert(canStartRemoteRecording(true,false,false));
    static_assert(canStartRemoteRecording(true,true,true));
    auto h264=keyframe("r37-synthetic/key.h264");
    auto h265=keyframe("r37-synthetic/key.h265");
    assert(!h264.empty() && !h265.empty());
    std::string err;
    auto now=std::chrono::system_clock::now();
    for(auto spec : {3,4,0}) {
        const auto& v=spec==3?h264:h265;
        Recorder r;
        AudioTrack af=spec==0?AudioTrack{}:AudioTrack{spec,16000,1};
        const auto path="r37-synthetic/test-"+std::to_string(spec)+".mkv";
        assert(r.open(path,now,spec==3?XMB_CODEC_H264:XMB_CODEC_H265,320,192,v.data(),v.size(),af,err));
        voice::Encoder e;
        if(spec) assert(e.open(spec,16000));
        int16_t pcm[320]{}; // silence generated in memory, no PC microphone
        for(int i=0;i<25;++i) {
            assert(r.writeVideo(v.data(),v.size(),i*40,true,err));
            if(spec) for(int j=0;j<2;++j) {
                auto encoded=e.encode(pcm);
                assert(!encoded.empty());
                assert(r.writeAudio(e.packet->data,e.packet->size,i*40+j*20,err));
            }
        }
        assert(r.hasAudio()==(spec!=0));
        assert(r.wroteAudio()==(spec!=0));
        r.close();
    }
    GlobalRecorder g;
    assert(g.start("r37-synthetic",{{"view0","physical","Synthetic L1","",false},
        {"view1","physical","Synthetic L2","Synthetic microphone",true}},err));
    assert(g.audioOwner("view1") && !g.audioOwner("view0"));
    g.declareAudioFormat("physical",4,16000);
    voice::Encoder e;
    assert(e.open(4,16000));
    int16_t pcm[320]{};
    for(int i=0;i<20;++i) {
        g.submitVideo("view0",h264.data(),h264.size(),XMB_CODEC_H264,320,192,i*40,true);
        g.submitVideo("view1",h265.data(),h265.size(),XMB_CODEC_H265,320,192,i*40,true);
        for(int j=0;j<2;++j) {
            assert(!e.encode(pcm).empty());
            g.submitAudio("physical",e.packet->data,e.packet->size,4,16000,i*40+j*20);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for(int i=0;i<100 && g.status().state==GlobalRecorder::State::Preparing;++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(g.status().state==GlobalRecorder::State::Recording);
    g.stop();
    std::cout<<"Recording policy + 3 single MKVs + dual video/shared audio MKV OK\n";
}

