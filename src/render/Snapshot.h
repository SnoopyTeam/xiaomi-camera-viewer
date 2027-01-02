#pragma once

#include <d3d11.h>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace xv::snapshot {
// Owned CPU copy of the complete source texture. No ImGui UI, zoom, or crop.
struct Frame {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;
};
struct Result {
    std::filesystem::path path;
    std::string error;
    [[nodiscard]] bool ok() const { return !path.empty() && error.empty(); }
};
// All images in one click share a UTC filename time and a local calendar day.
struct Stamp {
    SYSTEMTIME utc{};
    SYSTEMTIME local{};
};
[[nodiscard]] Stamp now();
[[nodiscard]] std::filesystem::path dayFolder(const std::filesystem::path& root, const Stamp& stamp);

struct NamedFrame {
    Frame frame;
    std::string name;
};
struct BatchResult {
    size_t requested = 0;
    size_t saved = 0;
    std::filesystem::path lastPath;
    std::string firstError;
};
inline constexpr uint64_t kBatchMaxBytes = 256ull * 1024 * 1024;
[[nodiscard]] bool fitsBatch(uint64_t used, uint64_t next);

// Call on the render thread with the app's D3D11 context lock held.
[[nodiscard]] bool readback(ID3D11Device* device, ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* view, Frame& frame, std::string& error);
// CPU-only work. Output is lossless PNG, with opaque alpha, and is committed
// without overwriting existing files. The label is local and never logged.
[[nodiscard]] Result savePng(const std::filesystem::path& root, const Frame& frame,
    std::string_view label, const Stamp& stamp);
[[nodiscard]] BatchResult saveBatch(const std::filesystem::path& root, const Stamp& stamp,
    std::vector<NamedFrame> frames, size_t skipped, std::string firstError);
[[nodiscard]] bool validFrame(const Frame& frame);
}

