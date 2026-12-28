#include "ui/Mosaic.h"
#include <cassert>
#include <cstdio>
using namespace xv::mosaic;
int main() {
    int cases=0;
    for(int n=1;n<=12;++n) for(int a=-1;a<n;++a) for(int b=a+1;b<n;++b)
    for(int columns=1;columns<=5;++columns) {
        std::vector<int> pairs(n,-1);
        if(a>=0){ pairs[a]=b; pairs[b]=a; }
        auto t=pack(pairs,columns);
        std::vector<int> seen(n);
        int next=0;
        for(auto& x:t) {
            assert(x.row*columns+x.column>=next && x.column+x.width<=columns);
            next=x.row*columns+x.column+x.width;
            seen[x.index]++;
            if(x.peer>=0) {seen[x.peer]++;assert(x.width==std::min(2,columns));}
            auto y=cycle(t,int(t.size()),x.index,false);
            assert(cycle(t,int(t.size()),y,true)==x.index);
            if(x.peer>=0) assert(cycle(t,int(t.size()),x.peer,false)==y);
        }
        for(int i:seen) assert(i==1);
        if(n==6 && columns==3) assert(t.back().row==1 && t.size()==(a<0?6:5));
        ++cases;
    }
    auto multi=pack({1,0,3,2,5,4},3);
    assert(multi.size()==3 && multi.back().row==2);
    printf("%d layouts and multi-pair OK\n",cases);
}
