#pragma once
#include <string_view>

namespace xv {
enum class SdLiveAction { Keep, Pause, Resume };

// Both lenses share one camera connection. Only resume workers we paused.
inline SdLiveAction sdLiveAction(std::string_view did, std::string_view card,
                                 bool running, bool paused, bool enabled) {
    if (!card.empty() && did == card)
        return running ? SdLiveAction::Pause : SdLiveAction::Keep;
    return paused && enabled && !running ? SdLiveAction::Resume : SdLiveAction::Keep;
}
}
