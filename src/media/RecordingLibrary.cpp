#include "media/RecordingLibrary.h"

#include <windows.h>
#include <algorithm>
#include <format>
#include <string_view>

namespace xv::recordingLibrary {
namespace fs = std::filesystem;
namespace {
std::wstring fold(std::wstring_view text) {
    if (text.empty()) return {};
    const int size = static_cast<int>(text.size());
    const int count = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
        text.data(), size, nullptr, 0, nullptr, nullptr, 0);
    if (!count) return std::wstring(text);
    std::wstring out(count, L'\0');
    if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
        text.data(), size, out.data(), count, nullptr, nullptr, 0)) return std::wstring(text);
    return out;
}
std::wstring fromUtf8(const std::string& value) {
    if (value.empty()) return {};
    const int size = static_cast<int>(value.size());
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, nullptr, 0);
    if (!n) return {};
    std::wstring output(n, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, output.data(), n)) return {};
    return output;
}
uint64_t combine(DWORD hi, DWORD lo) { return (uint64_t(hi) << 32) | lo; }
std::string modifiedTime(const FILETIME& time) {
    SYSTEMTIME utc{}, local{};
    if (!FileTimeToSystemTime(&time, &utc)) return {};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) local = utc;
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", local.wYear, local.wMonth,
        local.wDay, local.wHour, local.wMinute, local.wSecond);
}
bool validRelative(const fs::path& relative) {
    if (relative.empty() || relative.has_root_path()) return false;
    for (const auto& part : relative) {
        const auto& name = part.native();
        if (name.empty() || name == L"." || name == L".." || name.find(L':') != std::wstring::npos)
            return false;
    }
    return true;
}
bool directory(DWORD attrs) { return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY); }
bool cancelled(const std::atomic_bool* flag) { return flag && flag->load(std::memory_order_relaxed); }
}

std::string utf8(const fs::path& path) {
    auto u = path.u8string();
    return {reinterpret_cast<const char*>(u.data()), u.size()};
}
fs::path absoluteRoot(const fs::path& path) {
    if (path.empty()) return {};
    std::error_code ec;
    auto absolute = fs::absolute(path, ec);
    return ec ? fs::path{} : absolute.lexically_normal();
}
Kind kindOf(const fs::path& path) {
    auto ext = fold(path.extension().native());
    if (ext == L".mkv") return Kind::Mkv;
    if (ext == L".mp4") return Kind::Mp4;
    if (ext == L".png") return Kind::Png;
    return Kind::Any;
}
bool isVideo(Kind kind) { return kind == Kind::Mkv || kind == Kind::Mp4; }

Scan scan(const fs::path& path, const std::atomic_bool* cancel, Limits limits) {
    Scan result;
    result.root = absoluteRoot(path);
    if (cancelled(cancel)) { result.status = ScanStatus::Cancelled; return result; }
    if (result.root.empty()) { result.status = ScanStatus::Unavailable; return result; }
    const DWORD rootAttrs = GetFileAttributesW(result.root.c_str());
    if (rootAttrs == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        result.status = (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            ? ScanStatus::Missing : ScanStatus::Unavailable;
        return result;
    }
    if (!directory(rootAttrs)) { result.status = ScanStatus::Unavailable; return result; }

    std::error_code ec;
    ULARGE_INTEGER available{}, capacity{}, totalFree{};
    if (GetDiskFreeSpaceExW(result.root.c_str(), &available, &capacity, &totalFree)) {
        result.diskKnown = true; result.diskFree = available.QuadPart; result.diskTotal = capacity.QuadPart;
    }
    // Do not follow directory symlinks/junctions under the user's chosen root.
    fs::recursive_directory_iterator it(result.root, fs::directory_options::skip_permission_denied, ec), end;
    if (ec) { result.status = ScanStatus::Unavailable; return result; }
    size_t visited = 0;
    while (it != end) {
        if (cancelled(cancel)) { result.status = ScanStatus::Cancelled; result.entries.clear(); return result; }
        if (visited >= limits.visited || result.entries.size() >= limits.files) { result.limited = true; break; }
        ++visited;
        const auto& file = it->path();
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data)) {
            it.disable_recursion_pending();
            ++result.skipped;
        } else if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            it.disable_recursion_pending();
            ++result.skipped;
        } else if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (it.depth() >= limits.depth) { it.disable_recursion_pending(); result.limited = true; }
        } else if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DEVICE)) {
            try {
                const auto kind = kindOf(file);
                if (kind != Kind::Any) {
                    const auto relative = file.lexically_relative(result.root);
                    if (validRelative(relative)) {
                        Entry item;
                        item.relative = relative;
                        item.name = utf8(relative.filename());
                        item.folder = utf8(relative.parent_path());
                        item.searchKey = fold(relative.native());
                        item.modified = modifiedTime(data.ftLastWriteTime);
                        item.modifiedTicks = combine(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime);
                        item.bytes = combine(data.nFileSizeHigh, data.nFileSizeLow);
                        item.kind = kind;
                        result.entries.push_back(std::move(item));
                        auto& total = isVideo(kind) ? result.videoBytes : result.pngBytes;
                        total += std::min(result.entries.back().bytes, UINT64_MAX - total);
                    } else ++result.skipped;
                }
            } catch (const std::exception&) { ++result.skipped; }
        }
        it.increment(ec);
        if (ec) { ++result.skipped; ec.clear(); }
    }
    return result;
}

std::vector<size_t> filter(const Scan& listing, const Filter& options) {
    std::vector<size_t> indices;
    indices.reserve(listing.entries.size());
    auto query = fold(fromUtf8(options.query));
    if (!options.query.empty() && query.empty()) return indices;
    for (size_t i = 0; i < listing.entries.size(); ++i) {
        const auto& e = listing.entries[i];
        if (options.kind != Kind::Any && options.kind != e.kind) continue;
        if (!query.empty() && e.searchKey.find(query) == std::wstring::npos &&
            e.modified.find(options.query) == std::string::npos) continue;
        if (!options.date.empty() && !e.modified.starts_with(options.date)) continue;
        indices.push_back(i);
    }
    std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
        const auto& l = listing.entries[a]; const auto& r = listing.entries[b];
        if (options.order == Order::Largest && l.bytes != r.bytes) return l.bytes > r.bytes;
        if (options.order == Order::Name && l.searchKey != r.searchKey) return l.searchKey < r.searchKey;
        if (l.modifiedTicks != r.modifiedTicks) {
            return options.order == Order::Oldest ? l.modifiedTicks < r.modifiedTicks : l.modifiedTicks > r.modifiedTicks;
        }
        if (l.searchKey != r.searchKey) return l.searchKey < r.searchKey;
        return a < b;
    });
    return indices;
}

fs::path resolve(const fs::path& path, const fs::path& relative) {
    auto root = absoluteRoot(path);
    if (root.empty() || !validRelative(relative) || kindOf(relative) == Kind::Any ||
        !directory(GetFileAttributesW(root.c_str()))) return {};
    auto current = root;
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        current /= *it;
        const auto attrs = GetFileAttributesW(current.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) return {};
        auto next = it; ++next;
        if (next != relative.end()) {
            if (!directory(attrs)) return {};
        } else if (directory(attrs)) return {};
    }
    return current;
}
}
