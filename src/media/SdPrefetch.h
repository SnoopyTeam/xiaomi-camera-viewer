#pragma once
#include <cstddef>
namespace xv::sd {
constexpr bool shouldPrefetch(bool enabled, bool paused, bool saving,
                              std::size_t queued, std::size_t next, std::size_t total) {
    return enabled && !paused && !saving && queued == 0 && next < total;
}
}
