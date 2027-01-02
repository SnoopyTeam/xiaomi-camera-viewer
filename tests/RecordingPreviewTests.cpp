#include "media/RecordingPreview.h"
#include "media/RecordingLibrary.h"
#include "media/RecordingGallery.h"
#include "render/Snapshot.h"
#include <cassert>
#include <fstream>
#include <iostream>
#include <algorithm>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

namespace fs=std::filesystem;
using namespace xv;
static void makeVideo(const fs::path& path, const char* format) {
    AVFormatContext* out=nullptr;
    auto name=recordingLibrary::utf8(path);
    assert(avformat_alloc_output_context2(&out,nullptr,format,name.c_str())>=0);
    const auto* encoder=avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    assert(encoder);
    auto* c=avcodec_alloc_context3(encoder);
    assert(c);
    c->width=320; c->height=180; c->pix_fmt=AV_PIX_FMT_YUV420P;
    c->time_base={1,10}; c->framerate={10,1}; c->bit_rate=200000; c->gop_size=10;
    if(out->oformat->flags & AVFMT_GLOBALHEADER) c->flags|=AV_CODEC_FLAG_GLOBAL_HEADER;
    assert(avcodec_open2(c,encoder,nullptr)>=0);
    auto* st=avformat_new_stream(out,nullptr); assert(st);
    st->time_base=c->time_base;
    assert(avcodec_parameters_from_context(st->codecpar,c)>=0);
    assert(avio_open(&out->pb,name.c_str(),AVIO_FLAG_WRITE)>=0);
    assert(avformat_write_header(out,nullptr)>=0);
    auto* frame=av_frame_alloc(); auto* packet=av_packet_alloc();
    assert(frame && packet);
    frame->format=c->pix_fmt; frame->width=c->width; frame->height=c->height;
    assert(av_frame_get_buffer(frame,32)>=0);
    auto drain=[&]() {
        while(avcodec_receive_packet(c,packet)>=0) {
            av_packet_rescale_ts(packet,c->time_base,st->time_base);
            packet->stream_index=st->index;
            if(packet->duration<=0) packet->duration=av_rescale_q(1,c->time_base,st->time_base);
            assert(av_interleaved_write_frame(out,packet)>=0);
            av_packet_unref(packet);
        }
    };
    for(int i=0;i<10;++i) {
        assert(av_frame_make_writable(frame)>=0);
        for(int y=0;y<180;++y) std::fill_n(frame->data[0]+y*frame->linesize[0],320,uint8_t(100+i*2));
        for(int y=0;y<90;++y) {
            std::fill_n(frame->data[1]+y*frame->linesize[1],160,uint8_t(90));
            std::fill_n(frame->data[2]+y*frame->linesize[2],160,uint8_t(180));
        }
        frame->pts=i;
        assert(avcodec_send_frame(c,frame)>=0); drain();
    }
    assert(avcodec_send_frame(c,nullptr)>=0); drain();
    assert(av_write_trailer(out)>=0);
    av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&c);
    avio_closep(&out->pb); avformat_free_context(out);
}
int main(int argc,char** argv) {
    assert(argc==2);
    const auto root=recordingLibrary::absoluteRoot(fs::path(argv[1]));
    fs::create_directories(root);
    for(const auto& item : {std::pair{L"synthetic.mkv","matroska"},std::pair{L"synthetic.mp4","mp4"}}) {
        makeVideo(root/item.first,item.second);
        const auto p=recordingPreview::inspect(root,item.first);
        std::cout << recordingLibrary::utf8(item.first) << " " << p.width << "x" << p.height
            << " " << p.codec << " " << p.durationMs << " ms, preview bytes=" << p.rgba.size() << "\n";
        assert(p.width==320 && p.height==180 && p.videoTracks==1 && p.codec=="mpeg4");
        assert(p.durationMs>=900 && p.durationMs<=1100);
        assert(p.thumbWidth==160 && p.thumbHeight==90 && p.rgba.size()==160*90*4);
        assert(p.rgba[3]==255 && p.rgba[0]>p.rgba[2]);
    }
    snapshot::Frame image{320,180,std::vector<uint8_t>(320*180*4)};
    for(size_t i=0;i<image.bgra.size();i+=4) { image.bgra[i]=30; image.bgra[i+1]=60; image.bgra[i+2]=180; image.bgra[i+3]=255; }
    const auto result=snapshot::savePng(root,image,"Synthetic",snapshot::now());
    assert(result.ok());
    const auto p=recordingPreview::inspect(root,result.path.lexically_relative(root));
    assert(p.width==320 && p.height==180 && p.codec=="PNG" && p.durationMs==-1);
    assert(p.thumbWidth==160 && p.thumbHeight==90 && p.rgba.size()==160*90*4);
    assert(p.rgba[0]==180 && p.rgba[1]==60 && p.rgba[2]==30 && p.rgba[3]==255);
    const auto full=recordingPreview::loadPng(root,result.path.lexically_relative(root));
    assert(full.width==320 && full.height==180 && full.rgba.size()==320*180*4);
    for(size_t i=0;i<full.rgba.size();i+=4)
        assert(full.rgba[i]==180 && full.rgba[i+1]==60 && full.rgba[i+2]==30 && full.rgba[i+3]==255);
    assert(recordingPreview::loadPng(root,L"synthetic.mkv").rgba.empty());
    assert(recordingPreview::loadPng(root,L"..\\not-mine.png").rgba.empty());
    std::atomic_bool cancelled{true};
    assert(recordingPreview::loadPng(root,result.path.lexically_relative(root),&cancelled).rgba.empty());
    recordingLibrary::Scan listing;
    listing.entries.resize(5);
    listing.entries[0].kind=recordingLibrary::Kind::Png;
    listing.entries[1].kind=recordingLibrary::Kind::Mkv;
    listing.entries[2].kind=recordingLibrary::Kind::Png;
    listing.entries[3].kind=recordingLibrary::Kind::Png;
    listing.entries[4].kind=recordingLibrary::Kind::Mp4;
    recordingGallery::Cursor cursor;
    assert(cursor.open(listing,{3,1,0,4},3));
    assert(cursor.current()==3 && !cursor.previous() && cursor.next());
    assert(cursor.step(1) && cursor.current()==0 && cursor.previous() && !cursor.next());
    assert(!cursor.step(1) && cursor.step(-1) && cursor.current()==3);
    assert(!cursor.open(listing,{3,1,0,4},2) && !cursor.active());
    assert(!cursor.open(listing,{3,1,0,4},1) && !cursor.active());
    std::cout << "Full PNG pixels, gallery filtered order and bounds: PASS\n";

    std::ofstream(root/L"invalid.mp4") << "#EXTM3U\nhttps://invalid.invalid/not-a-media-file\n";
    assert(recordingPreview::inspect(root,L"invalid.mp4").rgba.empty());
    assert(recordingPreview::inspect(root,L"..\\synthetic.mkv").rgba.empty());
    std::atomic_bool cancel{true};
    assert(recordingPreview::inspect(root,L"synthetic.mkv",&cancel).rgba.empty());
    std::cout << "PNG, MKV, MP4, metadata, scaled RGBA, invalid format, traversal and cancellation: PASS\n";
}
