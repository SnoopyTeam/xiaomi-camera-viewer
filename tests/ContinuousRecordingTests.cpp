#include "media/AutomationPolicy.h"
#include "media/ContinuousRecording.h"
#include "media/NvrTimeline.h"
#include "media/NvrStorage.h"
#include "media/NvrRetention.h"
#include "media/RecordingWatch.h"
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
    namespace nv=xv::nvr;
    assert(wanted({AutoMode::Continuous,0,0,0},2,123));
    assert(!nv::spaceOkay(false,nv::gib*50,5));
    assert(!nv::spaceOkay(true,nv::gib*5-1,5));
    assert(nv::spaceOkay(true,nv::gib*5,5));
    assert(!nv::spaceOkay(true,nv::gib*5,5,true));
    assert(nv::spaceOkay(true,nv::gib*6,5,true));
    assert(nv::minutes(0)==1&&nv::minutes(90)==60);
    auto camera=nv::lensDirectory(fs::absolute(root),"synthetic-account","test|0","Test / : Camera");
    assert(camera!=nv::lensDirectory(fs::absolute(root),"another","test|0","Test / : Camera"));
    assert(camera!=nv::lensDirectory(fs::absolute(root),"synthetic-account","test|10","Test / : Camera"));
    assert(camera.parent_path()==fs::absolute(root)/nv::folderName);
    auto hour1=nv::hourDirectory(camera,2027,1,1,23),hour2=nv::hourDirectory(camera,2027,1,2,0);
    assert(hour1!=hour2&&hour2.filename()==L"00"&&hour2.parent_path().filename()==L"2027-01-02");
    for(auto& hour:{hour1,hour2}){
        auto clip=hour/L"continuous-test.mkv";
        assert(recorder.open(clip,system_clock::time_point(seconds(1760000000)),XMB_CODEC_H264,160,96,
            frames[0].data(),frames[0].size(),{XMB_CODEC_PCMA,8000,1},error));
        for(size_t i=0;i<frames.size();i++){
            auto at=t0+milliseconds(i*100);
            assert(recorder.writeVideoAt(frames[i].data(),frames[i].size(),i*100,true,at,error));
            assert(recorder.writeAudioAt(sample.data(),sample.size(),i*100+10,at+milliseconds(10),error));
        }
        recorder.close();checkClip(clip);
        assert(!er::eligiblePath(fs::absolute(root),clip));
    }
    namespace nt=xv::nvrTimeline;
    assert(!nt::parseDay("2027-02-29")&&!nt::parseDay("2027-1-01")&&!nt::parseDay("2027-01-00"));
    assert(nt::parseDay("2028-02-29"));
    const auto selectedDay=nt::parseDay("2027-01-02");assert(selectedDay); assert(nt::timeAt(*selectedDay,"00:01:00",selectedDay->begin)==selectedDay->begin+60000); assert(!nt::timeAt(*selectedDay,"25:00:00",selectedDay->begin));
    auto makeTimelineClip=[&](const fs::path& folder,int64_t stamp,const wchar_t* name){
        const auto clip=folder/name;
        assert(recorder.open(clip,system_clock::time_point(milliseconds(stamp)),XMB_CODEC_H264,160,96,
            frames[0].data(),frames[0].size(),{XMB_CODEC_PCMA,8000,1},error));
        for(size_t i=0;i<frames.size();i++){
            const auto time=t0+milliseconds(i*100);
            assert(recorder.writeVideoAt(frames[i].data(),frames[i].size(),i*100,true,time,error));
            assert(recorder.writeAudioAt(sample.data(),sample.size(),i*100+10,time+milliseconds(10),error));
        }
        recorder.close();
        return clip;
    };
    const auto before=makeTimelineClip(hour1,selectedDay->begin-300,L"continuous-midnight.mkv");
    const auto morning=makeTimelineClip(hour2,selectedDay->begin+60000,L"continuous-morning.mkv");
    const auto renamed=nv::lensDirectory(fs::absolute(root),"synthetic-account","test|0","Renamed");
    const auto other=makeTimelineClip(nv::hourDirectory(renamed,2027,1,2,0),selectedDay->begin+120000,L"continuous-renamed.mkv");
    const auto foreign=nv::lensDirectory(fs::absolute(root),"another","test|0","Foreign");
    makeTimelineClip(nv::hourDirectory(foreign,2027,1,2,0),selectedDay->begin+180000,L"continuous-foreign.mkv");
    const auto secondLens=nv::lensDirectory(fs::absolute(root),"synthetic-account","test|10","Other lens");
    makeTimelineClip(nv::hourDirectory(secondLens,2027,1,2,0),selectedDay->begin+240000,L"continuous-lens.mkv");
    const auto metadata=recordingPreview::interval(root,morning.lexically_relative(fs::absolute(root)));
    assert(metadata.startUtcMs==selectedDay->begin+60000 && metadata.durationMs>=600);
    const auto result=nt::scan(root,"synthetic-account","test|0",*selectedDay,{other});
    assert(result.clips.size()==2);
    assert(nt::at(result,selectedDay->begin));
    assert(nt::at(result,selectedDay->begin+60100));
    assert(!nt::at(result,selectedDay->begin+30000));
    assert(!nt::at(result,selectedDay->begin+120100));
    assert(!nt::at(result,selectedDay->end));
    const auto all=nt::scan(root,"synthetic-account","test|0",*selectedDay,{});
    assert(all.clips.size()==3&&nt::at(all,selectedDay->begin+120100));
    assert(!nt::at(all,selectedDay->begin+180100)&&!nt::at(all,selectedDay->begin+240100));
    for(const auto& clip:all.clips)assert(!nt::at(all,clip.end));
    std::atomic_bool cancelled{true};
    assert(nt::scan(root,"synthetic-account","test|0",*selectedDay,{},&cancelled).clips.empty());
    nt::Playlist playlist;
    playlist.root=root;playlist.account="synthetic-account";
    playlist.clips={{L"one.mkv",1000,10000},{L"contained.mkv",3000,5000},
        {L"overlap.mkv",9000,20000},{L"short-gap.mkv",21500,30000},{L"long-gap.mkv",40000,50000}};
    auto step=playlist.next();assert(step&&step->index==2&&step->offsetMs==1000&&step->gapMs==0);
    assert(!playlist.automaticStep(false,false,false)&&!playlist.automaticStep(true,true,false)&&!playlist.automaticStep(true,false,true));
    assert(playlist.automaticStep(true,false,false));
    playlist.automatic=false;assert(!playlist.automaticStep(true,false,false));playlist.automatic=true;
    playlist.current=2;step=playlist.next();assert(step&&step->index==3&&step->offsetMs==0&&step->gapMs==1500);
    assert(playlist.automaticStep(true,false,false));
    playlist.current=3;step=playlist.next();assert(step&&step->index==4&&step->gapMs==10000);
    assert(!playlist.automaticStep(true,false,false));
    assert(playlist.previous()&&playlist.previous()->index==2);
    playlist.current=4;assert(!playlist.next()&&!playlist.automaticStep(true,false,false));
    playlist.current=0;assert(!playlist.previous());
    namespace ns=xv::nvrStorage;
    const auto storageRoot=fs::absolute(root)/L"storage-test";
    const auto observation=ns::nowTicks();
    auto storageFile=[&](const std::string& account,const std::string& lens,const std::string& label,
                         const wchar_t* name,size_t count,uint64_t modified){
        const auto dir=nv::hourDirectory(nv::lensDirectory(storageRoot,account,lens,label),2027,1,1,12);
        fs::create_directories(dir);const auto path=dir/name;
        {std::ofstream out(path,std::ios::binary);out<<std::string(count,'x');assert(out.good());}
        const auto handle=CreateFileW(path.c_str(),FILE_WRITE_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
        assert(handle!=INVALID_HANDLE_VALUE);
        const FILETIME time{DWORD(modified),DWORD(modified>>32)};
        assert(SetFileTime(handle,nullptr,nullptr,&time));CloseHandle(handle);
        return path;
    };
    const auto recent=observation-ns::ticksPerDay/2,olderStamp=observation-2*ns::ticksPerDay;
    const auto oldClip=storageFile("nvr-account","lens-0","Original",L"continuous-old.mkv",100,olderStamp);
    const auto recentClip=storageFile("nvr-account","lens-0","Renamed",L"continuous-recent.mkv",200,recent);
    storageFile("nvr-account","lens-10","Second",L"continuous-lens.mkv",300,recent);
    storageFile("other-account","lens-0","Other",L"continuous-foreign.mkv",500,recent);
    storageFile("nvr-account","lens-0","Renamed",L"manual.mkv",600,recent);
    storageFile("nvr-account","lens-0","Renamed",L"continuous-wrong.mp4",700,recent);
    auto storage=ns::scan(storageRoot,"nvr-account",nullptr,ns::defaultLimit,observation);
    assert(storage.complete()&&storage.lenses.size()==2&&storage.total.bytes==600&&storage.total.recentBytes==500);
    assert(storage.total.files==3&&storage.total.recentFiles==2&&storage.total.olderFiles==1);
    assert(storage.lenses.at(ns::lensHash("lens-0")).bytes==300);
    assert(fs::file_size(oldClip)==100&&fs::file_size(recentClip)==200);
    assert(ns::scan(storageRoot,"other-account",nullptr,ns::defaultLimit,observation).total.bytes==500);
    assert(ns::scan(storageRoot,"unknown").total.files==0);
    const auto missing=ns::scan(storageRoot/L"missing","nvr-account");assert(!fs::exists(storageRoot/L"missing")&&missing.total.files==0);
    assert(ns::scan(storageRoot,"nvr-account",&cancelled).cancelled);
    const auto limited=ns::scan(storageRoot,"nvr-account",nullptr,1);assert(limited.limited&&!ns::estimatedHours(limited,5));
    storage.diskKnown=true;storage.free=nv::gib*5+500;storage.total.recentBytes=500;
    assert(ns::estimatedHours(storage,5)&&*ns::estimatedHours(storage,5)==24.);
    assert(ns::available(nv::gib*4,5)==0&&ns::available(nv::gib*6,5)==nv::gib);
    storage.total.olderFiles=0;assert(!ns::estimatedHours(storage,5));
    storage.total.olderFiles=1;storage.skipped=1;assert(!ns::estimatedHours(storage,5));
    std::cout<<"NVR storage: account/renamed lens grouping, 24-hour sizes, reserve, estimate, missing directory, scan limit and cancellation passed.\n";
    namespace nr=xv::nvrRetention;
    assert(!nr::due(olderStamp,observation,{0,1},nv::gib));
    assert(nr::due(olderStamp,observation,{0,1},nv::gib+1));
    assert(nr::due(olderStamp,observation,{1,0},0));
    assert(!nr::oldEnough(observation-10000000,observation));
    const auto retentionRoot=fs::absolute(root)/L"retention-test";
    auto closed=[&](const std::string& account,const std::string& lens,const wchar_t* name,uint64_t modified){
        const auto folder=nv::hourDirectory(nv::lensDirectory(retentionRoot,account,lens,"Synthetic"),2027,1,1,12);
        fs::create_directories(folder);
        const auto file=makeTimelineClip(folder,selectedDay->begin,name);
        const auto h=CreateFileW(file.c_str(),FILE_WRITE_ATTRIBUTES,0,nullptr,OPEN_EXISTING,0,nullptr);
        assert(h!=INVALID_HANDLE_VALUE);const FILETIME ft{DWORD(modified),DWORD(modified>>32)};
        assert(SetFileTime(h,nullptr,nullptr,&ft));CloseHandle(h);return file;
    };
    const auto deletable=closed("retention-account","lens-0",L"continuous-Test 2027-01-01 12-00-00 - 1-1.mkv",olderStamp);
    const auto protectedClip=closed("retention-account","lens-0",L"continuous-Test 2027-01-01 12-00-00 - 1-2.mkv",olderStamp);
    const auto recentProtected=closed("retention-account","lens-0",L"continuous-Test 2027-01-01 12-00-00 - 1-3.mkv",observation-10000000);
    const auto foreignClip=closed("other-account","lens-0",L"continuous-Test 2027-01-01 12-00-00 - 1-4.mkv",olderStamp);
    const auto manuallyNamed=closed("retention-account","lens-0",L"manual-Test 2027-01-01 12-00-00 - 1-5.mkv",olderStamp);
    const auto relativeProtected=protectedClip.lexically_relative(retentionRoot);
    assert(nr::protect(retentionRoot,"retention-account",relativeProtected,true));
    assert(nr::protectedFile(retentionRoot,"retention-account",relativeProtected).value_or(false));
    const auto dry=nr::plan(retentionRoot,"retention-account",{1,0},nullptr,observation);
    assert(dry.safe&&dry.files.size()==1&&dry.protectedCount==1&&fs::exists(deletable));
    assert(nr::plan(retentionRoot,"retention-account",{},nullptr,observation).files.empty());
    const auto candidate=dry.files.front();assert(candidate.identity.path==deletable);
    assert(!nr::retire(retentionRoot,"other-account",candidate,observation));
    const auto opened=CreateFileW(deletable.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
    assert(opened!=INVALID_HANDLE_VALUE);assert(!nr::retire(retentionRoot,"retention-account",candidate,observation));CloseHandle(opened);
    assert(nr::protect(retentionRoot,"retention-account",candidate.relative,true));
    assert(!nr::retire(retentionRoot,"retention-account",candidate,observation));
    assert(nr::protect(retentionRoot,"retention-account",candidate.relative,false));
    assert(nr::retire(retentionRoot,"retention-account",candidate,observation));
    assert(!fs::exists(deletable)&&fs::exists(protectedClip)&&fs::exists(recentProtected)&&fs::exists(foreignClip)&&fs::exists(manuallyNamed));
    assert(nr::protect(retentionRoot,"retention-account",relativeProtected,false));
    const auto stale=nr::plan(retentionRoot,"retention-account",{1,0},nullptr,observation);assert(stale.files.size()==1);
    {std::ofstream out(protectedClip,std::ios::binary|std::ios::app);out<<"changed";}
    assert(!nr::retire(retentionRoot,"retention-account",stale.files.front(),observation));
    assert(fs::exists(protectedClip));
    assert(!nr::plan(retentionRoot,"retention-account",{1,0},&cancelled,observation).safe);
    recording::RecordingWatch watch;
    using W=recording::WatchNotice;
    assert(watch.observe(true,false,"",0,0,100)==W::None);
    assert(watch.observe(true,false,"",0,0,45099)==W::None);
    assert(watch.observe(true,false,"",0,0,45100)==W::Stopped);
    assert(watch.observe(true,false,"",0,0,50000)==W::None);
    assert(watch.observe(true,true,"one.mkv",100,100,51000)==W::Resumed);
    assert(watch.observe(true,true,"two.mkv",50,50,96000)==W::None);
    assert(watch.observe(true,true,"two.mkv",50,50,141000)==W::Stopped);
    assert(watch.observe(false,false,"",0,0,142000)==W::None);
    assert(watch.observe(true,false,"",0,0,143000)==W::None);
    std::cout<<"NVR retention: preview, protected/active/foreign/recent/manual exclusions, identity recheck, cancellation and synthetic deletion passed; recording watch passed.\n";
    std::cout<<"Playlist: overlaps, small gaps, large gaps, EOF, pause, failure and manual navigation passed.\n";
    std::cout<<"Timeline: real MKV metadata, midnight overlap, gaps, name changes, active file exclusion and account/lens isolation passed.\n";
    std::cout<<"Continuous schedule, reserve and hysteresis, per-account/lens hourly folders and playable audio/video passed.\n";
    std::cout<<"Event pre-roll, playable audio/video, account isolation and scoped retention passed.\n";
    std::cout<<"Automation policy, "<<parts<<" independently playable audio/video segments and no-overwrite check passed.\n";
}
