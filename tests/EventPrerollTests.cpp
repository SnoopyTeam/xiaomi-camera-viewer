#include "media/AutomationPolicy.h"
#include "media/EventPreroll.h"
#include "media/EventRetention.h"
#include "media/GlobalRecorder.h"
#include "media/Recorder.h"
#include "xmbridge.h"
#include "EnableAssertions.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
#include <thread>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
using namespace xv;
using namespace xv::recording;
namespace fs=std::filesystem;
static void checkClip(const fs::path& path,int64_t minimumMs=0) {
    AVFormatContext* context=nullptr;
    auto u8=path.u8string(); std::string name(u8.begin(),u8.end());
    assert(avformat_open_input(&context,name.c_str(),nullptr,nullptr)>=0);
    assert(avformat_find_stream_info(context,nullptr)>=0);
    assert(context->duration>=minimumMs*1000);
    assert(context->nb_streams==2 && context->streams[1]->codecpar->codec_type==AVMEDIA_TYPE_AUDIO);
    auto* stream=context->streams[0];
    assert(stream->codecpar->width==160 && stream->codecpar->height==96);
    auto* codec=avcodec_find_decoder(stream->codecpar->codec_id);
    assert(codec); auto* decoder=avcodec_alloc_context3(codec);assert(decoder);
    assert(avcodec_parameters_to_context(decoder,stream->codecpar)>=0);
    assert(avcodec_open2(decoder,codec,nullptr)>=0);
    auto* packet=av_packet_alloc();auto* frame=av_frame_alloc();
    bool decoded=false;int count=0;int audioPackets=0;
    while(av_read_frame(context,packet)>=0) {
        if(packet->stream_index==1){++audioPackets;av_packet_unref(packet);continue;}
        if(count==0) assert(packet->flags&AV_PKT_FLAG_KEY);
        ++count;
        if(avcodec_send_packet(decoder,packet)>=0)
            while(avcodec_receive_frame(decoder,frame)>=0) decoded=true;
        av_packet_unref(packet);
    }
    avcodec_send_packet(decoder,nullptr);
    while(avcodec_receive_frame(decoder,frame)>=0)decoded=true;
    assert(count>=1 && decoded && audioPackets>0);
    av_frame_free(&frame);av_packet_free(&packet);avcodec_free_context(&decoder);
    avformat_close_input(&context);
}
int main(int argc,char** argv){
    assert(argc==2);
    Schedule t{AutoMode::Schedule,1,22*60,6*60};
    assert(!within(t,0,1319) && within(t,0,1320) && within(t,1,359) && !within(t,1,360));
    assert(!within(t,2,200));
    t={AutoMode::Schedule,64,23*60,60};
    assert(within(t,0,59) && !within(t,0,60));
    t={AutoMode::Schedule,1,480,480};
    assert(!within(t,0,479)&&within(t,0,480)&&within(t,1,479)&&!within(t,1,480));
    t={AutoMode::Schedule,127,0,0};assert(within(t,3,1111));
    t={AutoMode::Startup,0,0,0};assert(wanted(t,4,0));
    t.mode=AutoMode::Manual;assert(!wanted(t,4,0));
    Ownership own{true,false};own.manual();assert(!own.owned&&own.suppressed);own.outside();assert(!own.suppressed);
    assert(!rotateDue(0,10000,true) && !rotateDue(100,99,true) && !rotateDue(100,100,false) && rotateDue(100,100,true));
    assert(lowDisk(1,1024) && !lowDisk(0,0) && !lowDisk(1,1024ull*1024*1024));
    fs::path root=argv[1];fs::create_directories(root);
    // Actual independently decodable H264 keyframes, generated entirely offline.
    const auto* encoder=avcodec_find_encoder_by_name("libopenh264");assert(encoder);
    auto* c=avcodec_alloc_context3(encoder);assert(c);c->width=160;c->height=96;
    c->pix_fmt=AV_PIX_FMT_YUV420P;c->time_base={1,10};c->framerate={10,1};c->gop_size=1;c->bit_rate=200000;
    assert(avcodec_open2(c,encoder,nullptr)>=0);
    auto* f=av_frame_alloc();auto* packet=av_packet_alloc();assert(f&&packet);
    f->format=c->pix_fmt;f->width=c->width;f->height=c->height;assert(av_frame_get_buffer(f,32)>=0);
    std::vector<std::vector<uint8_t>> frames;
    for(int i=0;i<8;i++){
        assert(av_frame_make_writable(f)>=0);
        for(int y=0;y<96;y++)std::fill_n(f->data[0]+y*f->linesize[0],160,static_cast<uint8_t>(80+i*7));
        for(int y=0;y<48;y++){std::fill_n(f->data[1]+y*f->linesize[1],80,100);std::fill_n(f->data[2]+y*f->linesize[2],80,155);}
        f->pts=i;f->pict_type=AV_PICTURE_TYPE_I;
        assert(avcodec_send_frame(c,f)>=0);
        while(avcodec_receive_packet(c,packet)>=0){
            assert(packet->flags&AV_PKT_FLAG_KEY);
            frames.emplace_back(packet->data,packet->data+packet->size);
            av_packet_unref(packet);
        }
    }
    avcodec_send_frame(c,nullptr);while(avcodec_receive_packet(c,packet)>=0){frames.emplace_back(packet->data,packet->data+packet->size);av_packet_unref(packet);}
    av_frame_free(&f);av_packet_free(&packet);avcodec_free_context(&c);
    assert(frames.size()>=6);
    for(const auto& frame:frames)assert(!videoParameterSets(frame.data(),frame.size(),XMB_CODEC_H264).empty());
    std::string error;GlobalRecorder writer;segmentLimitMs.store(150);
    assert(writer.start(root,{{"synthetic-video","synthetic-source","Test","Synthetic audio",true}},error,L"synthetic.mkv"));
    writer.declareAudioFormat("synthetic-source",XMB_CODEC_PCMA,8000);
    const std::vector<uint8_t> sample(160,0xd5);
    for(size_t i=0;i<frames.size();i++){
        const auto& frame=frames[i];writer.submitVideo("synthetic-video",frame.data(),frame.size(),XMB_CODEC_H264,160,96,int64_t(i)*100,true);
        writer.submitAudio("synthetic-source",sample.data(),sample.size(),XMB_CODEC_PCMA,8000,int64_t(i)*100+10);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    writer.stop();segmentLimitMs.store(0);
    int parts=0;for(auto& it:fs::directory_iterator(root))if(it.path().extension()==L".mkv"){checkClip(it.path());++parts;}
    assert(parts>=3);
    const auto original=root/L"synthetic.mkv";
    const auto size=fs::file_size(original);
    Recorder recorder;
    assert(!recorder.open(original,std::chrono::system_clock::now(),XMB_CODEC_H264,160,96,
        frames[0].data(),frames[0].size(),{},error));
    assert(fs::file_size(original)==size);checkClip(original);
    namespace er=xv::eventRecording;
    using namespace std::chrono;
    er::Preroll ring;
    const auto t0=er::Clock::now()-seconds(8);
    for(size_t i=0;i<frames.size();i++){
        const auto& frame=frames[i];const auto at=t0+seconds(i);
        ring.push(frame.data(),frame.size(),true,true,XMB_CODEC_H264,0,160,96,0,at,4);
        ring.push(sample.data(),sample.size(),false,false,XMB_CODEC_PCMA,8000,0,0,0,at+milliseconds(10),4);
    }
    const auto at=t0+seconds(frames.size());
    ring.trim(at,4);
    assert(!ring.packets().empty()&&ring.packets().front().opening);
    assert(at-ring.packets().front().arrived>=seconds(3));
    assert(at-ring.packets().front().arrived<=seconds(5));
    const auto testDir=er::root(fs::absolute(root))/L"synthetic-camera"/L"2026-01-01";
    fs::create_directories(testDir);
    const auto eventFile=testDir/L"event-1-synthetic.mkv";
    const auto& first=ring.packets().front();
    assert(recorder.open(eventFile,system_clock::now(),XMB_CODEC_H264,160,96,
        first.data.data(),first.data.size(),{XMB_CODEC_PCMA,8000,1},error));
    for(auto& packet:ring.packets()){
        if(packet.video)assert(recorder.writeVideoAt(packet.data.data(),packet.data.size(),packet.pts,
                            packet.keyframe,packet.arrived,error));
        else assert(recorder.writeAudioAt(packet.data.data(),packet.data.size(),packet.pts,packet.arrived,error));
    }
    assert(recorder.writeVideoAt(frames.back().data(),frames.back().size(),0,true,at,error));
    assert(recorder.durationMs()>=3000);
    recorder.close();checkClip(eventFile,3000);
    assert(ring.bytes()<=er::maxBytes);
    ring.trim(at,0);assert(ring.bytes()==0&&ring.packets().empty());
    er::Preroll tiny(1);
    tiny.push(frames[0].data(),frames[0].size(),true,true,XMB_CODEC_H264,0,160,96,0,t0,4);
    assert(tiny.bytes()==0);
    er::report({"synthetic-account",1,eventFile,4000});
    assert(er::take("different-account").empty());
    assert(er::take("synthetic-account").size()==1);
    const auto manual=testDir/L"manual.mkv";
    fs::copy_file(eventFile,manual);
    const auto changed=testDir/L"event-2-changed.mkv";
    fs::copy_file(eventFile,changed);
    const auto unregistered=testDir/L"event-3-unregistered.mkv";
    fs::copy_file(eventFile,unregistered);
    const auto now=er::utcNow(),old=now-uint64_t(2)*86400*10000000;
    auto backdate=[&](const fs::path& path){
        HANDLE h=CreateFileW(path.c_str(),FILE_WRITE_ATTRIBUTES,0,nullptr,OPEN_EXISTING,0,nullptr);
        assert(h!=INVALID_HANDLE_VALUE);
        FILETIME when{DWORD(old),DWORD(old>>32)};
        assert(SetFileTime(h,nullptr,nullptr,&when));CloseHandle(h);
    };
    backdate(eventFile);backdate(manual);backdate(changed);backdate(unregistered);
    auto eventId=er::identify(eventFile),manualId=er::identify(manual),changedId=er::identify(changed);
    assert(eventId&&manualId&&changedId);
    {std::ofstream extra(changed,std::ios::app|std::ios::binary);extra<<"changed";}
    assert(er::eligiblePath(fs::absolute(root),eventFile));
    assert(er::retire(fs::absolute(root),*eventId,0,now)==er::DeleteResult::Skipped);
    assert(er::retire(fs::absolute(root),*manualId,1,now)==er::DeleteResult::Skipped);
    assert(er::retire(fs::absolute(root),*changedId,1,now)==er::DeleteResult::Skipped);
    assert(er::retire(fs::absolute(root),*eventId,1,now)==er::DeleteResult::Deleted);
    assert(!fs::exists(eventFile)&&fs::exists(manual)&&fs::exists(changed)&&fs::exists(unregistered));
    std::cout<<"Event pre-roll, playable audio/video, account isolation and scoped retention passed.\n";
    std::cout<<"Automation policy, "<<parts<<" independently playable audio/video segments and no-overwrite check passed.\n";
}
