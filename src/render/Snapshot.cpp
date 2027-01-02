#include "render/Snapshot.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <limits>

namespace xv::snapshot {
namespace {
using Microsoft::WRL::ComPtr;
constexpr uint64_t kMaxBytes = 128ull * 1024 * 1024;
constexpr uint32_t kMaxDimension = 8192;
bool dimensionsOk(uint32_t w, uint32_t h) {
    return w && h && w <= kMaxDimension && h <= kMaxDimension &&
        uint64_t(w) * h * 4 <= kMaxBytes;
}
std::string hrError(const char* operation, HRESULT hr) {
    return std::format("{} (0x{:08X})", operation, static_cast<uint32_t>(hr));
}
std::wstring safeLabel(std::string_view label) {
    // UTF-8 conversion with a bounded basename. Invalid UTF-8 gets a safe name.
    if (label.empty() || label.size() > 4096) return L"image";
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, label.data(),
        static_cast<int>(label.size()), nullptr, 0);
    if (!count) return L"image";
    std::wstring name(count, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, label.data(),
        static_cast<int>(label.size()), name.data(), count)) return L"image";
    for (auto& c : name) if (c < 32 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) c = L'-';
    if (name.size() > 64) {
        name.resize(64);
        if (name.back() >= 0xD800 && name.back() <= 0xDBFF) name.pop_back();
    }
    while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
    return name.empty() ? L"image" : name;
}
struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    bool ok() const { return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE; }
};
struct TempFile {
    std::filesystem::path path;
    bool owned = false;
    ~TempFile() { if (owned) { std::error_code ec; std::filesystem::remove(path, ec); } }
};
HRESULT encode(const std::filesystem::path& file, const Frame& frame) {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr)) return hr;
    ComPtr<IWICStream> stream;
    if (FAILED(hr = factory->CreateStream(stream.GetAddressOf()))) return hr;
    if (FAILED(hr = stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE))) return hr;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf()))) return hr;
    if (FAILED(hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return hr;
    ComPtr<IWICBitmapFrameEncode> output;
    ComPtr<IPropertyBag2> options;
    if (FAILED(hr = encoder->CreateNewFrame(output.GetAddressOf(), options.GetAddressOf()))) return hr;
    if (FAILED(hr = output->Initialize(options.Get()))) return hr;
    if (FAILED(hr = output->SetSize(frame.width, frame.height))) return hr;
    // Capture opaque RGB, rather than copying the decoder surface's undefined
    // alpha. One temporary row avoids a second full-frame allocation.
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(hr = output->SetPixelFormat(&format))) return hr;
    if (!IsEqualGUID(format, GUID_WICPixelFormat24bppBGR)) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    const UINT stride = frame.width * 3;
    std::vector<uint8_t> row(stride);
    for (UINT y = 0; y < frame.height; ++y) {
        const auto* src = frame.bgra.data() + size_t(y) * frame.width * 4;
        for (UINT x = 0; x < frame.width; ++x) {
            row[3*x] = src[4*x]; row[3*x+1] = src[4*x+1]; row[3*x+2] = src[4*x+2];
        }
        if (FAILED(hr = output->WritePixels(1, stride, stride, row.data()))) return hr;
    }
    if (FAILED(hr = output->Commit())) return hr;
    return encoder->Commit();
}
}

bool validFrame(const Frame& frame) {
    return dimensionsOk(frame.width, frame.height) &&
        frame.bgra.size() == size_t(frame.width) * frame.height * 4;
}

bool readback(ID3D11Device* device, ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* view, Frame& frame, std::string& error) {
    frame = {}; error.clear();
    if (!device || !context || !view) { error = "No decoded frame"; return false; }
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; view->GetDesc(&vd);
    if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || vd.Texture2D.MostDetailedMip != 0) {
        error = "Unsupported video texture"; return false;
    }
    ComPtr<ID3D11Resource> resource; view->GetResource(resource.GetAddressOf());
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture))) { error = "Unsupported video texture"; return false; }
    D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.ArraySize != 1 ||
        desc.SampleDesc.Count != 1 || !dimensionsOk(desc.Width, desc.Height)) {
        error = "Unsupported video size or format"; return false;
    }
    Frame copy; copy.width = desc.Width; copy.height = desc.Height;
    copy.bgra.resize(size_t(copy.width) * copy.height * 4);
    desc.MipLevels = 1; desc.ArraySize = 1; desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ; desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf());
    if (FAILED(hr)) { error = hrError("Create staging texture", hr); return false; }
    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture.Get(), 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) { error = hrError("Read video texture", hr); return false; }
    const size_t rowBytes = size_t(copy.width) * 4;
    if (!mapped.pData || mapped.RowPitch < rowBytes) {
        context->Unmap(staging.Get(), 0); error = "Invalid video row pitch"; return false;
    }
    for (uint32_t y = 0; y < copy.height; ++y)
        std::memcpy(copy.bgra.data() + y * rowBytes,
            static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, rowBytes);
    context->Unmap(staging.Get(), 0);
    frame = std::move(copy);
    return true;
}

Stamp now() {
    Stamp stamp;
    GetSystemTime(&stamp.utc);
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &stamp.utc, &stamp.local)) stamp.local = stamp.utc;
    return stamp;
}

std::filesystem::path dayFolder(const std::filesystem::path& root, const Stamp& stamp) {
    return root / std::format(L"{:04}-{:02}-{:02}", stamp.local.wYear, stamp.local.wMonth, stamp.local.wDay);
}

bool fitsBatch(uint64_t used, uint64_t next) {
    return next && used <= kBatchMaxBytes && next <= kBatchMaxBytes - used;
}

Result savePng(const std::filesystem::path& root, const Frame& frame, std::string_view label, const Stamp& stamp) {
    if (!validFrame(frame)) return {{}, "Invalid frame"};
    if (root.empty()) return {{}, "No capture folder"};
    ComApartment apartment;
    if (!apartment.ok()) return {{}, hrError("COM initialization", apartment.result)};
    try {
        const auto directory = dayFolder(root, stamp);
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) return {{}, "Cannot create capture folder"};
        GUID id{};
        HRESULT hr = CoCreateGuid(&id);
        if (FAILED(hr)) return {{}, hrError("Unique filename", hr)};
        wchar_t guid[40]{};
        if (!StringFromGUID2(id, guid, 40)) return {{}, "Cannot generate filename"};
        const SYSTEMTIME& now = stamp.utc;
        const auto stem = std::format(L"{:04}-{:02}-{:02}_{:02}-{:02}-{:02}-{:03}Z - {} - {}",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
            safeLabel(label), std::wstring_view(guid).substr(1,36));
        const auto finalPath = directory / (stem + L".png");
        TempFile temporary{directory / (stem + L".part")};
        HANDLE file = CreateFileW(temporary.path.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return {{}, "Cannot create capture file"};
        temporary.owned = true;
        CloseHandle(file);
        hr = encode(temporary.path, frame);
        if (FAILED(hr)) return {{}, hrError("PNG encoding", hr)};
        if (!MoveFileExW(temporary.path.c_str(), finalPath.c_str(), MOVEFILE_WRITE_THROUGH))
            return {{}, "Cannot finish capture file"};
        temporary.owned = false;
        return {finalPath, {}};
    } catch (const std::exception&) {
        return {{}, "Capture could not be saved"};
    }
}

BatchResult saveBatch(const std::filesystem::path& root, const Stamp& stamp,
    std::vector<NamedFrame> frames, size_t skipped, std::string firstError) {
    BatchResult result{frames.size() + skipped, 0, {}, std::move(firstError)};
    for (auto& item : frames) {
        auto saved = savePng(root, item.frame, item.name, stamp);
        item.frame = {}; // release each RGB copy immediately after encoding
        if (saved.ok()) {
            ++result.saved;
            result.lastPath = std::move(saved.path);
        } else if (result.firstError.empty()) {
            result.firstError = std::move(saved.error);
        }
    }
    return result;
}
}
