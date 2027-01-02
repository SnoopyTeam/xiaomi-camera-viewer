#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xv::recordingPreview {
struct Interval { int64_t startUtcMs=-1,durationMs=-1; };
[[nodiscard]] Interval interval(const std::filesystem::path& root,const std::filesystem::path& relative,const std::atomic_bool* cancel=nullptr);
struct Preview {
    int width = 0, height = 0;
    int thumbWidth = 0, thumbHeight = 0;
    int videoTracks = 0;
    int64_t durationMs = -1;
    std::string codec;
    std::vector<uint8_t> rgba;
};
// Bounded, read-only preview; never opens audio or another media URL.
[[nodiscard]] Preview inspect(const std::filesystem::path& root,
    const std::filesystem::path& relative, const std::atomic_bool* cancel = nullptr);
struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
};
// Full original PNG dimensions, with the same bounded input and path checks.
[[nodiscard]] Image loadPng(const std::filesystem::path& root,
    const std::filesystem::path& relative, const std::atomic_bool* cancel = nullptr);
}
