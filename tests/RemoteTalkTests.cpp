#include "config/Config.h"
#include <cassert>
#include <cstdio>

int main() {
    xv::CameraConfig camera;
    for (const char* model : {"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a"}) {
        camera.model = model;
        for (const char* channel : {"", "0", "1", "10"}) {
            camera.channel = channel;
            camera.remoteAudio = false;
            assert(!xv::supportsRemoteTalk(camera));
            camera.remoteAudio = true;
            assert(xv::supportsRemoteTalk(camera) == (camera.channel.empty() || camera.channel == "0"));
        }
    }
    camera.model = "unknown";
    camera.channel = "0";
    assert(!xv::supportsRemoteTalk(camera));
    std::puts("Remote talk model, lens and opt-in scope OK");
}
