#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
namespace xv {
struct TileFootprint {
    float w,h;
    static inline thread_local float width=0,height=0;
    TileFootprint(float x,float y):w(width),h(height) {
        width=std::max(1.f,x); height=std::max(1.f,y);
    }
    ~TileFootprint(){ width=w; height=h; }
    static uint32_t levels(uint32_t x,uint32_t y) {
        if(width<=0 || height<=0) return 0; // original full chain outside live tiles
        float ratio=std::max(x/width,y/height);
        if (ratio<=1.f) return 1; // no downscale: no mip generation needed
        // Include both trilinear samples and one spare level for edge rounding.
        const int limit=1+int(std::floor(std::log2(std::max(x,y))));
        return std::clamp(2+int(std::ceil(std::log2(std::max(1.f,ratio)))),1,limit);
    }
};
}
