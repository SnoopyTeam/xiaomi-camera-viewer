#include "media/Voice.h"
#include <cassert>
#include <iostream>
int main() {
    xv::voice::Encoder bad;
    assert(!bad.open(0,8000));
    for(int codec:{3,4,5,6}) for(int rate:{8000,16000}) {
        xv::voice::Encoder e;
        assert(e.open(codec,rate));
        int16_t pcm[320]{};
        for(int i=0;i<100;++i) {
            for(int j=0;j<e.samples;++j) pcm[j]=int16_t((i*13+j*31)%4000-2000);
            auto encoded=e.encode(pcm);
            assert(!encoded.empty());
            uint8_t bytes[1200];
            int n=av_base64_decode(bytes,encoded.c_str(),sizeof(bytes));
            assert(n>0 && n==e.packet->size && memcmp(bytes,e.packet->data,n)==0);
            if(codec!=4) assert(n==e.samples*(codec==5?2:1));
        }
    }
    {
        xv::voice::Encoder e;
        assert(e.open(4,16000,40));
        assert(e.samples==640 && e.rate==16000);
        int16_t pcm[640]{};
        for(int i=0;i<100;++i) {
            for(int j=0;j<e.samples;++j) pcm[j]=int16_t((i*13+j*31)%4000-2000);
            auto encoded=e.encode(pcm);
            assert(!encoded.empty());
            uint8_t bytes[1200];
            int n=av_base64_decode(bytes,encoded.c_str(),sizeof(bytes));
            assert(n>0 && n==e.packet->size);
            assert(e.packet->duration==640);
        }
    }
    xv::voice::Encoder badDuration;
    assert(!badDuration.open(4,16000,80));
    std::cout<<"900 synthetic voice frames OK, including Opus 40 ms"<<std::endl;
}
