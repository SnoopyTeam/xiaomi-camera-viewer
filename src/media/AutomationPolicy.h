#pragma once
#include <atomic>
#include <cstdint>
#include <algorithm>

namespace xv::recording {
inline std::atomic<int64_t> segmentLimitMs{0};
constexpr bool rotateDue(int64_t limit, int64_t elapsed, bool keyframe) {
    return limit > 0 && elapsed >= limit && keyframe;
}
enum class AutoMode { Manual, Startup, Schedule, Continuous };
struct Schedule {
    AutoMode mode = AutoMode::Manual;
    int days = 127; // Monday bit 0, Sunday bit 6
    int start = 0;
    int end = 0;
};
constexpr bool within(const Schedule& s, int weekday, int minute) {
    if (s.mode != AutoMode::Schedule || weekday < 0 || weekday > 6 ||
        minute < 0 || minute >= 1440) return false;
    const bool today = (s.days & (1 << weekday)) != 0;
    const bool yesterday = (s.days & (1 << ((weekday+6)%7))) != 0;
    if (s.start < s.end) return today && minute >= s.start && minute < s.end;
    // Equal times are a 24-hour window beginning at the selected hour.
    return (today && minute >= s.start) || (yesterday && minute < s.end);
}
constexpr bool wanted(const Schedule& s, int weekday, int minute) {
    return s.mode == AutoMode::Startup || s.mode == AutoMode::Continuous || within(s,weekday,minute);
}
struct Ownership {
    bool owned = false;
    bool suppressed = false;
    void manual() { owned=false; suppressed=true; }
    void outside() { owned=false; suppressed=false; }
};
constexpr bool lowDisk(int thresholdGiB, uint64_t freeBytes) {
    return thresholdGiB > 0 && freeBytes < uint64_t(thresholdGiB)*1024*1024*1024;
}
}
