#include "media/RecordingPreview.h"
#include "media/RecordingLibrary.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <charconv>
#include <string_view>
#include <memory>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

namespace xv::recordingPreview {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr int64_t maxPixels = 16 * 1024 * 1024;
bool validSize(int w, int h) {
    return w > 0 && h > 0 && w <= 8192 && h <= 8192 && int64_t(w)*h <= maxPixels;
}
bool cancelled(const std::atomic_bool* flag) { return flag && flag->load(std::memory_order_relaxed); }
void thumbSize(Preview& p, int w, int h) {
    const double ratio = std::min({1.0, 160.0/w, 90.0/h});
    p.thumbWidth = std::max(1, int(w*ratio));
    p.thumbHeight = std::max(1, int(h*ratio));
}
struct ComSession {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComSession() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
Preview png(const std::filesystem::path& file, const std::atomic_bool* cancel, bool full = false) {
    Preview p;
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (!GetFileAttributesExW(file.c_str(),GetFileExInfoStandard,&attrs) ||
        attrs.nFileSizeHigh || attrs.nFileSizeLow>64u*1024*1024 ||
        (attrs.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) return p;
    ComSession com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return p;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_READ)) ||
        FAILED(factory->CreateDecoder(GUID_ContainerFormatPng, nullptr, &decoder)) ||
        FAILED(decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand)) ||
        FAILED(decoder->GetFrame(0, &frame))) return p;
    UINT w=0,h=0;
    if (FAILED(frame->GetSize(&w,&h)) || !validSize(int(w),int(h))) return p;
    p.width=int(w); p.height=int(h); p.codec="PNG";
    if (cancelled(cancel)) return p;
    IWICBitmapSource* source = frame.Get();
    if (full) {
        p.thumbWidth = p.width; p.thumbHeight = p.height;
    } else {
        thumbSize(p,p.width,p.height);
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(frame.Get(),p.thumbWidth,p.thumbHeight,WICBitmapInterpolationModeFant))) return p;
        source = scaler.Get();
    }
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source,GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,
            nullptr,0,WICBitmapPaletteTypeCustom))) return p;
    p.rgba.resize(size_t(p.thumbWidth)*p.thumbHeight*4);
    if (cancelled(cancel) || FAILED(converter->CopyPixels(nullptr,p.thumbWidth*4,UINT(p.rgba.size()),p.rgba.data())) || cancelled(cancel))
        p.rgba.clear();
    return p;
}
struct FileReader {
    HANDLE handle = INVALID_HANDLE_VALUE;
    int64_t size = 0;
    int64_t remaining = 32 * 1024 * 1024;
    const std::atomic_bool* cancel = nullptr;
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(3);
    ~FileReader() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    bool stop() const { return cancelled(cancel) || Clock::now() >= deadline; }
};
int interrupt(void* opaque) { return static_cast<FileReader*>(opaque)->stop() ? 1 : 0; }
int readPacket(void* opaque, uint8_t* buf, int count) {
    auto& r = *static_cast<FileReader*>(opaque);
    if (r.stop()) return AVERROR_EXIT;
    if (r.remaining <= 0) return AVERROR(EIO);
    DWORD actual = 0;
    if (!ReadFile(r.handle,buf,DWORD(std::min<int64_t>(count,r.remaining)),&actual,nullptr)) return AVERROR(EIO);
    r.remaining -= actual;
    return actual ? int(actual) : AVERROR_EOF;
}
int64_t seekPacket(void* opaque, int64_t offset, int whence) {
    auto& r = *static_cast<FileReader*>(opaque);
    if (r.stop()) return AVERROR_EXIT;
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return r.size;
    LARGE_INTEGER base{}, position{}, zero{};
    if (whence == SEEK_CUR) {
        if (!SetFilePointerEx(r.handle,zero,&base,FILE_CURRENT)) return AVERROR(EIO);
    } else if (whence == SEEK_END) base.QuadPart = r.size;
    else if (whence != SEEK_SET) return AVERROR(EINVAL);
    if (offset < -base.QuadPart || offset > r.size-base.QuadPart) return AVERROR(EINVAL);
    position.QuadPart = base.QuadPart + offset;
    if (!SetFilePointerEx(r.handle,position,&base,FILE_BEGIN)) return AVERROR(EIO);
    return base.QuadPart;
}
int denyOpen(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) { return AVERROR(EACCES); }
struct Input {
    AVFormatContext* fmt = nullptr;
    AVIOContext* io = nullptr;
    ~Input() {
        if (fmt) avformat_close_input(&fmt);
        if (io) { av_freep(&io->buffer); avio_context_free(&io); }
    }
};
struct Codec {
    AVCodecContext* ctx = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    ~Codec() { avcodec_free_context(&ctx); av_packet_free(&packet); av_frame_free(&frame); }
};
Preview video(const std::filesystem::path& file, bool mkv, const std::atomic_bool* cancel) {
    Preview p;
    FileReader r;
    r.cancel = cancel;
    r.handle = CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    LARGE_INTEGER size{};
    BY_HANDLE_FILE_INFORMATION info{};
    if (r.handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(r.handle,&info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) ||
        !GetFileSizeEx(r.handle,&size) || size.QuadPart <= 0) return p;
    r.size = size.QuadPart;
    Input in;
    auto* buffer = static_cast<uint8_t*>(av_malloc(32768));
    if (!buffer) return p;
    in.io = avio_alloc_context(buffer,32768,0,&r,readPacket,nullptr,seekPacket);
    if (!in.io) { av_free(buffer); return p; }
    in.fmt = avformat_alloc_context();
    if (!in.fmt) return p;
    in.fmt->pb = in.io;
    in.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    in.fmt->interrupt_callback = {interrupt,&r};
    in.fmt->io_open = denyOpen;
    in.fmt->probesize = 1024 * 1024;
    in.fmt->max_analyze_duration = AV_TIME_BASE;
    in.fmt->max_streams = 32;
    const auto* demuxer = av_find_input_format(mkv ? "matroska" : "mov");
    if (!demuxer || r.stop() || avformat_open_input(&in.fmt,nullptr,demuxer,nullptr) < 0) return p;
    int selected = -1;
    for (unsigned i=0;i<in.fmt->nb_streams;++i) {
        const auto* st = in.fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            ++p.videoTracks;
            if (selected < 0) selected = int(i);
        }
    }
    if (selected < 0) return p;
    const auto* st = in.fmt->streams[selected];
    const auto* par = st->codecpar;
    p.codec = avcodec_get_name(par->codec_id);
    if (validSize(par->width,par->height)) { p.width=par->width; p.height=par->height; }
    if (in.fmt->duration != AV_NOPTS_VALUE && in.fmt->duration >= 0)
        p.durationMs = in.fmt->duration / 1000;
    else if (st->duration != AV_NOPTS_VALUE && st->duration >= 0 && st->time_base.num > 0 && st->time_base.den > 0)
        p.durationMs = av_rescale_q(st->duration,st->time_base,AVRational{1,1000});
    const auto* decoder = avcodec_find_decoder(par->codec_id);
    if (!decoder || r.stop()) return p;
    Codec c;
    c.ctx = avcodec_alloc_context3(decoder);
    if (!c.ctx || !c.frame || !c.packet || avcodec_parameters_to_context(c.ctx,par) < 0) return p;
    c.ctx->thread_count = 1;
    c.ctx->max_pixels = maxPixels;
    if (avcodec_open2(c.ctx,decoder,nullptr) < 0) return p;
    bool got = false;
    for (int i=0;i<96 && !r.stop();++i) {
        if (av_read_frame(in.fmt,c.packet) < 0) {
            if (!r.stop() && avcodec_send_packet(c.ctx,nullptr) >= 0)
                got = avcodec_receive_frame(c.ctx,c.frame) >= 0;
            break;
        }
        if (c.packet->stream_index == selected && avcodec_send_packet(c.ctx,c.packet) >= 0)
            got = avcodec_receive_frame(c.ctx,c.frame) >= 0;
        av_packet_unref(c.packet);
        if (got) break;
    }
    if (!got || r.stop() || !validSize(c.frame->width,c.frame->height)) return p;
    p.width = c.frame->width; p.height = c.frame->height;
    thumbSize(p,p.width,p.height);
    // Pad destination rows for SIMD implementations and copy only visible pixels.
    const int stride = (p.thumbWidth*4+63)&~63;
    std::vector<uint8_t> padded(size_t(stride)*p.thumbHeight+64);
    auto* sws = sws_getContext(p.width,p.height,static_cast<AVPixelFormat>(c.frame->format),
        p.thumbWidth,p.thumbHeight,AV_PIX_FMT_RGBA,SWS_BILINEAR,nullptr,nullptr,nullptr);
    if (!sws) return p;
    uint8_t* dst[] = {padded.data(),nullptr,nullptr,nullptr};
    const int lines[] = {stride,0,0,0};
    const int rows = sws_scale(sws,c.frame->data,c.frame->linesize,0,p.height,dst,lines);
    sws_freeContext(sws);
    if (rows != p.thumbHeight || r.stop()) return p;
    p.rgba.resize(size_t(p.thumbWidth)*p.thumbHeight*4);
    for (int y=0;y<p.thumbHeight;++y)
        std::copy_n(padded.data()+size_t(y)*stride,p.thumbWidth*4,p.rgba.data()+size_t(y)*p.thumbWidth*4);
    return p;
}
}
// Read the closed Matroska header without decoding any packets or contacting other URLs.
Interval interval(const std::filesystem::path& root,const std::filesystem::path& relative,const std::atomic_bool* cancel) {
    Interval result;
    if(cancelled(cancel)||recordingLibrary::kindOf(relative)!=recordingLibrary::Kind::Mkv)return result;
    try {
        const auto file=recordingLibrary::resolve(root,relative);
        if(file.empty())return result;
        FileReader r;r.cancel=cancel;
        // Refuse concurrent writers, including a segment still being recorded.
        r.handle=CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        LARGE_INTEGER size{};BY_HANDLE_FILE_INFORMATION info{};
        if(r.handle==INVALID_HANDLE_VALUE||!GetFileInformationByHandle(r.handle,&info)||
            (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))||
            !GetFileSizeEx(r.handle,&size)||size.QuadPart<=0)return result;
        r.size=size.QuadPart;
        Input in;auto* buffer=static_cast<uint8_t*>(av_malloc(32768));
        if(!buffer)return result;
        in.io=avio_alloc_context(buffer,32768,0,&r,readPacket,nullptr,seekPacket);
        if(!in.io){av_free(buffer);return result;}
        in.fmt=avformat_alloc_context();
        if(!in.fmt)return result;
        in.fmt->pb=in.io;in.fmt->flags|=AVFMT_FLAG_CUSTOM_IO;
        in.fmt->interrupt_callback={interrupt,&r};in.fmt->io_open=denyOpen;
        in.fmt->probesize=1024*1024;in.fmt->max_streams=32;
        const auto* demuxer=av_find_input_format("matroska");
        if(!demuxer||avformat_open_input(&in.fmt,nullptr,demuxer,nullptr)<0||r.stop())return result;
        const auto* tag=av_dict_get(in.fmt->metadata,"xv_recording_start_utc_ms",nullptr,0);
        if(!tag||!tag->value||in.fmt->duration<=0)return result;
        const std::string_view value(tag->value);
        int64_t start=-1;
        const auto parsed=std::from_chars(value.data(),value.data()+value.size(),start);
        if(parsed.ec!=std::errc{}||parsed.ptr!=value.data()+value.size()||start<0)return result;
        bool videoTrack=false;
        for(unsigned i=0;i<in.fmt->nb_streams;++i)
            if(in.fmt->streams[i]->codecpar->codec_type==AVMEDIA_TYPE_VIDEO&&
                !(in.fmt->streams[i]->disposition&AV_DISPOSITION_ATTACHED_PIC))videoTrack=true;
        if(videoTrack)result={start,in.fmt->duration/1000};
    } catch(...) {}
    return result;
}

Preview inspect(const std::filesystem::path& root,const std::filesystem::path& relative,const std::atomic_bool* cancel) {
    if (cancelled(cancel)) return {};
    try {
        const auto file = recordingLibrary::resolve(root,relative);
        if (file.empty() || cancelled(cancel)) return {};
        const auto kind = recordingLibrary::kindOf(file);
        if (kind == recordingLibrary::Kind::Png) return png(file,cancel);
        if (recordingLibrary::isVideo(kind)) return video(file,kind==recordingLibrary::Kind::Mkv,cancel);
    } catch (...) {}
    return {};
}
Image loadPng(const std::filesystem::path& root,const std::filesystem::path& relative,const std::atomic_bool* cancel) {
    if (cancelled(cancel) || recordingLibrary::kindOf(relative)!=recordingLibrary::Kind::Png) return {};
    try {
        const auto file = recordingLibrary::resolve(root,relative);
        if (file.empty() || cancelled(cancel)) return {};
        auto p = png(file,cancel,true);
        if (!p.rgba.empty() && !cancelled(cancel)) return {p.width,p.height,std::move(p.rgba)};
    } catch (...) {}
    return {};
}
}
