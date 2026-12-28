#include "config/Config.h"
#include <cassert>
#include <cstdio>

int main() {
    xv::CameraConfig camera;
    for (const char* model : {"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "isa.camera.hlc8a"}) {
        camera.model = model;
        camera.channel = "";
        assert(xv::supportsRemotePtz(camera));
        camera.channel = "0";
        assert(xv::supportsRemotePtz(camera));
        camera.channel = "1";
        assert(!xv::supportsRemotePtz(camera));
        camera.channel = "10";
        assert(!xv::supportsRemotePtz(camera));
    }
    for (const char* model : {"chuangmi.camera.075ae1", "unknown"}) {
        camera.model = model;
        camera.channel = "0";
        assert(!xv::supportsRemotePtz(camera));
    }
    std::puts("Remote PTZ model/lens scope OK");
}
