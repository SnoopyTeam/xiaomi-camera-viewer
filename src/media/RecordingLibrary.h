#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xv::recordingLibrary {
enum class Kind { Any, Mkv, Mp4, Png };
enum class Order { Newest, Oldest, Name, Largest };
enum class ScanStatus { Ready, Missing, Unavailable, Cancelled };
struct Entry {
    std::filesystem::path relative;
    std::string name;
    std::string folder;
    std::wstring searchKey;
    std::string modified; // local Windows time, not necessarily recording start
    uint64_t modifiedTicks = 0;
    uint64_t bytes = 0;
    Kind kind = Kind::Any;
};
struct Limits {
    size_t visited = 50000;
    size_t files = 20000;
    int depth = 12;
};
struct Scan {
    std::filesystem::path root;
    std::vector<Entry> entries;
    ScanStatus status = ScanStatus::Ready;
    size_t skipped = 0;
    bool limited = false;
    uint64_t videoBytes = 0, pngBytes = 0, diskFree = 0, diskTotal = 0;
    bool diskKnown = false;
};
struct Filter {
    std::string query;
    std::string date;
    Kind kind = Kind::Any;
    Order order = Order::Newest;
};
[[nodiscard]] Kind kindOf(const std::filesystem::path& path);
[[nodiscard]] bool isVideo(Kind kind);
[[nodiscard]] std::string utf8(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path absoluteRoot(const std::filesystem::path& path);
[[nodiscard]] Scan scan(const std::filesystem::path& root, const std::atomic_bool* cancel = nullptr,
    Limits limits = {});
[[nodiscard]] std::vector<size_t> filter(const Scan& listing, const Filter& options);
// Ensure the selected file still exists inside the configured root and does
// not go via an untrusted child reparse point. This does not open the media.
[[nodiscard]] std::filesystem::path resolve(const std::filesystem::path& root,
    const std::filesystem::path& relative);
}
