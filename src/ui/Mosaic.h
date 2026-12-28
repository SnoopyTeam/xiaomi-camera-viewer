#pragma once
#include <algorithm>
#include <vector>
namespace xv::mosaic {
struct Tile {
    int index, peer=-1, row=0, column=0, width=1;
    bool contains(int i) const { return index==i || (peer>=0 && peer==i); }
};
inline std::vector<Tile> pack(const std::vector<int>& pairs,int columns) {
    columns=std::max(1,columns);
    std::vector<Tile> result;
    result.reserve(pairs.size());
    for(int i=0;i<int(pairs.size());++i) {
        const int j=pairs[i];
        const bool pair=j>=0 && j<int(pairs.size()) && i!=j && pairs[j]==i;
        if(pair && j<i) continue;
        result.push_back({i,pair?j:-1,0,0,pair && columns>1?2:1});
    }
    int row=0,col=0;
    for(auto it=result.begin(); it!=result.end(); ++it) {
        if(col+it->width>columns) {
            // Fill the last column with the next single view, keeping other views in order.
            auto single=std::find_if(it+1,result.end(),[](auto& t){return t.width==1;});
            if(single!=result.end()) std::rotate(it,single,single+1);
            else {++row; col=0;}
        }
        it->row=row; it->column=col;
        col+=it->width;
        if(col==columns) {++row;col=0;}
    }
    return result;
}
inline int cycle(const std::vector<Tile>& tiles,int count,int selected,bool back) {
    if(count<=0) return selected;
    for(int i=0;i<count;++i) if(tiles[i].contains(selected))
        return tiles[(i+(back?count-1:1))%count].index;
    return tiles[back?count-1:0].index;
}
}
