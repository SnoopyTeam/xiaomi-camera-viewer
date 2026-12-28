#pragma once
#include <string_view>
#include <string>
#include <cstddef>

namespace xv::recording {

// Decide from the actual route, not the configured Auto/Online preference.
constexpr bool audioAllowed(std::string_view route, bool localAudio, bool remoteAudio) {
    return route == "cs2-relay" ? remoteAudio : localAudio;
}

// Prefer a lens that is already receiving real audio; if equally ready,
// prefer the primary. Negative score means this lens did not opt in.
constexpr int audioOwnerScore(std::string_view route, bool localAudio, bool remoteAudio,
                              bool audioReady, bool primary) {
    return audioAllowed(route,localAudio,remoteAudio) ? (audioReady ? 2 : 0)+(primary ? 1 : 0) : -1;
}

// The unique ordinal prevents collisions for duplicate camera names or names
// which become identical after sanitising. Keep UTF-8 intact when truncating.
inline std::string separateFileName(std::size_t ordinal, std::string_view title) {
    std::string name(title);
    for (char& c : name) {
        if (static_cast<unsigned char>(c) < 0x20 ||
            std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) c = '-';
    }
    if (name.size() > 120) {
        std::size_t n = 120;
        while (n > 0 && (static_cast<unsigned char>(name[n]) & 0xc0) == 0x80) --n;
        name.resize(n);
    }
    if (name.empty()) name = "Camera";
    return (ordinal < 10 ? "0" : "") + std::to_string(ordinal) + " - " + name + ".mkv";
}

constexpr bool canStartRemoteRecording(bool live, bool remoteAudio, bool audioReady) {
    return live && (!remoteAudio || audioReady);
}
}
