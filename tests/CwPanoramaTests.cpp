#include <format>
#include "ui/CwPanorama.h"
#include <cassert>
#include <cstdio>
using namespace xv;
int main(){
    ImGui::CreateContext();
    auto& io=ImGui::GetIO();
    io.IniFilename=nullptr;
    io.DisplaySize={1920,1080};
    io.BackendFlags|=ImGuiBackendFlags_RendererHasTextures;
    ImGui::NewFrame();
    ImDrawList* dl=ImGui::GetBackgroundDrawList();
    CameraConfig c;
    c.did="unit"; c.model="chuangmi.camera.072ae2"; assert(!wide::supported(c));
    c.model="chuangmi.camera.075ae1"; assert(wide::supported(c));
    int n=0;
    for(int overlap:{0,1,50,300}) for(int shift:{-150,0,150})
    for(int blend:{0,12,60}) for(float scale:{1.f,2.f,8.f}) for(float t:{0.f,.5f,1.f}) {
        VideoCrop z; z.focus(scale,t,t);
        wide::Settings cfg{true,overlap,shift,blend};
        int first=dl->VtxBuffer.Size;
        wide::compose(dl,ImTextureID(1),ImTextureID(2),{0,0},{1700,420},cfg,z);
        float end=0;
        for(int i=first;i<dl->VtxBuffer.Size;i+=4){
            auto& a=dl->VtxBuffer[i]; auto& b=dl->VtxBuffer[i+2];
            assert(a.pos.x<=end+.01f && b.pos.x<=1700.01f);
            assert(a.pos.x>=-.01f && b.pos.x>=a.pos.x);
            assert(a.uv.x>=-.0001f && b.uv.x<=1.0001f && a.uv.y>=-.0001f && b.uv.y<=1.0001f);
            end=std::max(end,b.pos.x);
        }
        assert(end>1699.99f);
        ++n;
    }
    ImGui::EndFrame(); ImGui::DestroyContext();
    printf("Panorama: %d layouts passed\n",n);
}
