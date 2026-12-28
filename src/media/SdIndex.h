#pragma once
#include <string_view>

namespace xv {
// The bridge rejects a header-only index or a table with no valid rows.
// Transport errors should still reach the user without a second request.
inline bool emptySdIndex(bool ok, bool hasClips, std::string_view error) {
    if (ok) return !hasClips;
    return error.starts_with("recordings: no readable clips in ") ||
           (error.starts_with("recordings: ") && error.ends_with(" bytes is too short for an index"));
}
}
