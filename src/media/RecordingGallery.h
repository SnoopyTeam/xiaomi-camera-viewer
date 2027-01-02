#pragma once
#include "media/RecordingLibrary.h"
#include <algorithm>
#include <cstddef>
#include <vector>

namespace xv::recordingGallery {
struct Cursor {
    std::vector<size_t> ids;
    size_t index = 0;
    [[nodiscard]] bool active() const { return index < ids.size(); }
    [[nodiscard]] size_t current() const { return active() ? ids[index] : SIZE_MAX; }
    [[nodiscard]] bool previous() const { return active() && index > 0; }
    [[nodiscard]] bool next() const { return active() && index + 1 < ids.size(); }
    void close() { ids.clear(); index = 0; }
    bool open(const recordingLibrary::Scan& scan,const std::vector<size_t>& filtered,size_t selected) {
        close();
        for (auto id : filtered)
            if (id < scan.entries.size() && scan.entries[id].kind == recordingLibrary::Kind::Png) ids.push_back(id);
        const auto it=std::find(ids.begin(),ids.end(),selected);
        if (it==ids.end()) { close(); return false; }
        index=size_t(it-ids.begin());
        return true;
    }
    bool step(int direction) {
        if (direction < 0 && previous()) { --index; return true; }
        if (direction > 0 && next()) { ++index; return true; }
        return false;
    }
};
}
