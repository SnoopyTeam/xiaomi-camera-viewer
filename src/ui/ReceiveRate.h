#pragma once
#include <cstdint>
#include <optional>

namespace xv::ui {
// Rate of media payload bytes delivered by the bridge, not interface traffic.
// Sample a two-second window, reset on route/counter/time discontinuities.
struct ReceiveRate {
    bool initialized = false;
    uint64_t previous = 0;
    double sampledAt = 0;
    std::optional<double> kbps;
    void observe(uint64_t bytes, double now, bool live) {
        const double elapsed = now - sampledAt;
        if (!live || !initialized || bytes < previous || elapsed < 0 || elapsed > 6.0) {
            initialized = live;
            previous = bytes;
            sampledAt = now;
            kbps.reset();
            return;
        }
        if (elapsed < 2.0) return;
        kbps = (double(bytes - previous) / 1024.0) / elapsed;
        previous = bytes;
        sampledAt = now;
    }
};
}
