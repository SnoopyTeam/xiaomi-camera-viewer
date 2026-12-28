#include "media/SdPrefetch.h"
using xv::sd::shouldPrefetch;
static_assert(shouldPrefetch(true,false,false,0,1,2));
static_assert(!shouldPrefetch(false,false,false,0,1,2));
static_assert(!shouldPrefetch(true,true,false,0,1,2));
static_assert(!shouldPrefetch(true,false,true,0,1,2));
static_assert(!shouldPrefetch(true,false,false,1,1,2));
static_assert(!shouldPrefetch(true,false,false,0,2,2));
int main() { return 0; }
