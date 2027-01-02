#include "render/Snapshot.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <vector>
#include <future>

using Microsoft::WRL::ComPtr;
using namespace xv::snapshot;

static void verifyPng(const std::filesystem::path& path, const Frame& before) {
    ComPtr<IWICImagingFactory> factory;
    assert(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()))));
    ComPtr<IWICBitmapDecoder> decoder;
    assert(SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf())));
    ComPtr<IWICBitmapFrameDecode> source;
    assert(SUCCEEDED(decoder->GetFrame(0, source.GetAddressOf())));
    UINT w=0,h=0; assert(SUCCEEDED(source->GetSize(&w,&h)));
    assert(w==before.width && h==before.height);
    ComPtr<IWICFormatConverter> convert;
    assert(SUCCEEDED(factory->CreateFormatConverter(convert.GetAddressOf())));
    assert(SUCCEEDED(convert->Initialize(source.Get(),GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone,nullptr,0,WICBitmapPaletteTypeCustom)));
    std::vector<uint8_t> pixels(size_t(w)*h*4);
    assert(SUCCEEDED(convert->CopyPixels(nullptr,w*4,static_cast<UINT>(pixels.size()),pixels.data())));
    for(size_t p=0;p<pixels.size();p+=4) {
        assert(pixels[p]==before.bgra[p] && pixels[p+1]==before.bgra[p+1] && pixels[p+2]==before.bgra[p+2]);
        assert(pixels[p+3]==255);
    }
}
int main(int argc,char** argv) {
    assert(argc==2); const std::filesystem::path folder=argv[1];
    assert(SUCCEEDED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)));
    {
    Frame source; source.width=257; source.height=33; source.bgra.resize(size_t(source.width)*source.height*4);
    for(uint32_t y=0;y<source.height;++y) for(uint32_t x=0;x<source.width;++x) {
        auto i=(size_t(y)*source.width+x)*4; source.bgra[i]=uint8_t(x); source.bgra[i+1]=uint8_t(y*7);
        source.bgra[i+2]=uint8_t(255-x); source.bgra[i+3]=uint8_t((x+y)%255);
    }
    Stamp stamp{};
    stamp.utc.wYear=2027; stamp.utc.wMonth=1; stamp.utc.wDay=1;
    stamp.utc.wHour=23; stamp.utc.wMinute=59; stamp.utc.wSecond=59; stamp.utc.wMilliseconds=123;
    stamp.local=stamp.utc; stamp.local.wDay=2; stamp.local.wHour=0;
    const auto day=folder/L"2027-01-02";
    assert(dayFolder(folder,stamp)==day);
    assert(fitsBatch(0,1) && fitsBatch(kBatchMaxBytes-1,1));
    assert(!fitsBatch(0,0) && !fitsBatch(kBatchMaxBytes,1) && !fitsBatch(UINT64_MAX,1));
    assert(validFrame(source));
    assert(!validFrame(Frame{}));
    assert(!validFrame(Frame{8192,8192,{}}));
    assert(!savePng(folder,Frame{},"no frame",stamp).ok());
    // Real WIC encoding, verify every decoded RGB pixel, including padded odd-width rows.
    const auto one=savePng(folder,source,"Synthetic / lens: \"A\" <..>",stamp);
    if(!one.ok()) std::cerr<<one.error<<'\n';
    assert(one.ok() && one.path.parent_path()==day && one.path.extension()==L".png");
    verifyPng(one.path,source);
    const auto two=savePng(folder,source,"Synthetic / lens: \"A\" <..>",stamp);
    assert(two.ok() && two.path!=one.path && std::filesystem::exists(one.path));
    verifyPng(two.path,source);
    for(const auto& item:std::filesystem::directory_iterator(day)) assert(item.path().extension()==L".png");
    std::cout << "WIC PNG: exact RGB, opaque alpha, distinct files, no temporary files\n";
    // Save six different source images, in one worker, plus a failed and an omitted source.
    std::vector<NamedFrame> frames;
    std::vector<Frame> expected;
    for (int i=0;i<6;++i) {
        Frame f=source;
        for (size_t j=0;j<f.bgra.size();j+=4) f.bgra[j]=uint8_t(i*37);
        expected.push_back(f);
        frames.push_back({std::move(f),"Batch lens "+std::to_string(i)});
    }
    frames.push_back({{}, "invalid"});
    const auto key=one.path.stem().wstring();
    const auto batchRoot=folder/(L"batch-"+key.substr(key.size()-36));
    auto task=std::async(std::launch::async,[&](){
        return saveBatch(batchRoot,stamp,std::move(frames),1,"No decoded frame");
    });
    const auto batch=task.get();
    assert(batch.requested==8 && batch.saved==6 && batch.firstError=="No decoded frame");
    assert(batch.lastPath.parent_path()==batchRoot/L"2027-01-02");
    std::vector<bool> found(6);
    for(const auto& item:std::filesystem::directory_iterator(batchRoot/L"2027-01-02")) {
        assert(item.path().extension()==L".png");
        auto name=item.path().filename().wstring();
        assert(name.starts_with(L"2027-01-01_23-59-59-123Z"));
        for(int i=0;i<6;++i) if(name.find(L"Batch lens "+std::to_wstring(i)+L" - ")!=std::wstring::npos) {
            assert(!found[i]); found[i]=true; verifyPng(item.path(),expected[i]);
        }
    }
    for(bool seen:found) assert(seen);
    auto failed=saveBatch(batchRoot,stamp,{{{},"invalid"}},0,{});
    assert(failed.requested==1 && failed.saved==0 && !failed.firstError.empty());
    // An invalid destination must not report success.
    auto badDestination=saveBatch(one.path,stamp,{{source,"bad folder"}},0,{});
    assert(badDestination.requested==1 && badDestination.saved==0);
    std::cout << "Batch: six independent PNGs, local calendar day, common UTC timestamp, partial failures and bounded memory\n";
    // WARP permits testing GPU staging readback without a camera or vendor GPU.
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    HRESULT hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr,0,D3D11_SDK_VERSION,device.GetAddressOf(),&level,context.GetAddressOf());
    assert(SUCCEEDED(hr));
    D3D11_TEXTURE2D_DESC desc{}; desc.Width=source.width; desc.Height=source.height;
    desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM; desc.ArraySize=1; desc.MipLevels=2;
    desc.SampleDesc.Count=1; desc.Usage=D3D11_USAGE_DEFAULT; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture; assert(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,texture.GetAddressOf())));
    context->UpdateSubresource(texture.Get(),0,nullptr,source.bgra.data(),source.width*4,0);
    ComPtr<ID3D11ShaderResourceView> view; assert(SUCCEEDED(device->CreateShaderResourceView(texture.Get(),nullptr,view.GetAddressOf())));
    Frame copied; std::string err;
    assert(!readback(device.Get(),context.Get(),nullptr,copied,err));
    assert(readback(device.Get(),context.Get(),view.Get(),copied,err));
    assert(copied.width==source.width && copied.height==source.height && copied.bgra==source.bgra);
    auto three=savePng(folder,copied,"WARP copy",stamp); assert(three.ok()); verifyPng(three.path,source);
    // Wrong SRV or mip level must not produce a capture.
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; vd.Format=desc.Format; vd.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MostDetailedMip=1; vd.Texture2D.MipLevels=1;
    ComPtr<ID3D11ShaderResourceView> mip; assert(SUCCEEDED(device->CreateShaderResourceView(texture.Get(),&vd,mip.GetAddressOf())));
    assert(!readback(device.Get(),context.Get(),mip.Get(),copied,err) && copied.bgra.empty());
    std::cout << "D3D11 WARP: full-resolution mip 0 readback matches all BGRA pixels\nPASS\n";
    }
    CoUninitialize();
}
