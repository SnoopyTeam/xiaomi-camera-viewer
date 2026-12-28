#include "ui/ReceiveRate.h"
#include <cassert>
int main() {
    xv::ui::ReceiveRate r;
    r.observe(0,0,false); assert(!r.kbps);
    r.observe(1024,1,true); assert(!r.kbps);
    r.observe(2048,2,true); assert(!r.kbps);
    r.observe(1024+204800,3,true); assert(r.kbps && *r.kbps==100);
    r.observe(1024+204800,5,true); assert(r.kbps && *r.kbps==0);
    r.observe(100,6,true); assert(!r.kbps);
    r.observe(4196,8,true); assert(r.kbps && *r.kbps==2);
    r.observe(8196,20,true); assert(!r.kbps);
    r.observe(10000,21,false); assert(!r.kbps);
    r.observe(10000,22,true); assert(!r.kbps);
    r.observe(30480,24,true); assert(r.kbps && *r.kbps==10);
}
