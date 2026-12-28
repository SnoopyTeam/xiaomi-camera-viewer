#pragma once
#include <cstdint>
namespace xv::dual {
inline bool overlaps(int64_t start, int duration, int64_t from, int64_t until) {
    return duration > 0 && start < until && start + duration > from;
}
inline int64_t peerTimeMs(int64_t masterMs, int32_t offsetMs) {
    return masterMs + offsetMs;
}
inline bool overlapsMs(int64_t startSec, int32_t durationSec, int64_t fromMs, int64_t untilMs) {
    return durationSec > 0 && startSec * 1000 < untilMs && (startSec + durationSec) * 1000 > fromMs;
}
inline int64_t relativeMs(int64_t pts, int64_t first) {
    return pts > first ? pts - first : 0;
}
inline bool visible(int64_t frameMs, int64_t targetMs) {
    return frameMs >= 0 && frameMs <= targetMs && targetMs - frameMs <= 350;
}
}
