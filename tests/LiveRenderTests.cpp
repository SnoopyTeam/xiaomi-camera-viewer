#include "media/LiveWake.h"
#include "render/TileFootprint.h"
#include <cassert>
#include <cstdio>
int main(){
    auto& e=xv::liveWake();
    assert(e.event);
    e.begin();
    assert(WaitForSingleObject(e.event,0)==WAIT_TIMEOUT);
    e.signal();
    assert(WaitForSingleObject(e.event,0)==WAIT_OBJECT_0);
    e.begin();
    assert(WaitForSingleObject(e.event,0)==WAIT_TIMEOUT);
    int n=0;
    for(int w=72;w<=4096;w+=8) for(int h=40;h<=2160;h+=17){
        xv::TileFootprint t{float(w),float(h)};
        for(auto x:{2304,2560}) {
            auto levels=xv::TileFootprint::levels(x,x*9/16);
            assert(levels>=1 && levels<=12);
            assert((1u<<(levels-1))>=std::max(float(x)/w,float(x*9/16)/h));
            ++n;
        }
    }
    assert(xv::TileFootprint::levels(2304,1296)==0);
    {xv::TileFootprint t{2560,1440}; assert(xv::TileFootprint::levels(2560,1440)==1);}
    {xv::TileFootprint t{1280,720}; assert(xv::TileFootprint::levels(2560,1440)>=2);}

    printf("LiveWake OK; %d mip tests passed\n",n);
}
