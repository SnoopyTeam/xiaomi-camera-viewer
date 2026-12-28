#include "ui/CloudRoute.h"
#include <cassert>
#include <iostream>
using namespace xv;
using namespace xv::remote;
int main() {
    assert(allowDirect(1,-704090001) && allowDirect(1,-706012015));
    assert(!allowDirect(2,-706012015) && !allowDirect(1,0) && !allowDirect(4,-704090001));
    auto list=Json::parse(R"({"ok":true,"devices":[{"did":"test","model":"isa.camera.hlc8a"}]})");
    assert(listed(list,"test","isa.camera.hlc8a"));
    assert(!listed(list,"unknown","isa.camera.hlc8a") && !listed(list,"test","chuangmi.camera.075ae1"));
    list["ok"]=false;
    assert(!listed(list,"test","isa.camera.hlc8a"));
    auto a=route("chuangmi.camera.072ae2");
    auto b=route("chuangmi.camera.075ae1");
    auto c=route("isa.camera.hlc8a");
    assert(a.service==24 && a.query==3 && a.start==1 && a.stop==2);
    assert(b.service==19 && b.query==1 && b.start==3 && b.stop==4);
    assert(c.service==12 && c.query==3 && c.start==1 && c.stop==2);
    assert(!route("chuangmi.camera.021a04").service);
    assert(inputs(a,0)==Json::array({2,0}) && inputs(b,1)==Json::array({2,1}));
    assert(inputs(c,0)==Json::array({2}));
    assert(inputs(b,10,1)==Json::array({1,10}));
    uint64_t down=0;
    assert(!wantsCloud(0,false,1,down));
    assert(wantsCloud(1,true,2,down));
    assert(!wantsCloud(2,false,100,down));
    assert(!wantsCloud(2,false,12099,down));
    assert(wantsCloud(2,false,12100,down));
    assert(!wantsCloud(2,true,12101,down) && !down);
    assert(!wantsCloud(2,false,12102,down));
    assert(inputs(a,0,1)==Json::array({1,0}) && inputs(b,1,1)==Json::array({1,1}));
    assert(inputs(c,0,1)==Json::array({1}));
    assert(manifestTimes[0]==2 && manifestTimes[maxAttempts-1]==50);
    for(int n=1;n<maxAttempts;n++) {
        assert(retryManifest(404,n) && retryManifest(503,n));
        assert(manifestTimes[n]>manifestTimes[n-1]);
    }
    assert(!retryManifest(404,maxAttempts) && !retryManifest(404,0));
    assert(!retryManifest(403,1) && !retryManifest(401,1) && !retryManifest(200,2));
    assert(output(Json::parse(R"({"result":{"out":[{"piid":1,"value":3},{"piid":9,"value":1}]}})"),9)==1);
    assert(output(Json::parse(R"({"result":{"out":[2,1,1]}})"),9)==2);
    assert(output(Json::object(),5).is_null());
    assert(trusted("https://cdn.mi.com/live/index.m3u8?x=3"));
    for(auto invalid:{"http://mi.com/a","https://127.0.0.1/a","https://mi.com@other.org/a",
                      "https://evilmi.com/a","https://mi.com.other.org/a","https://test.mi.com:8000/x",
                      "file:///test","https://test.mi.com\\other/a"})
        assert(!trusted(invalid));
    std::cout<<"Cloud route checks OK\n";
}
