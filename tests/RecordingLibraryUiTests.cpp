#include "app/App.h"
#include "ui/Views.h"
#include "ui/Locale.h"
#include "render/Snapshot.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <cassert>
#include <fstream>
#include <iostream>
#include <thread>

using namespace xv;

static void frame(App& app) {
    ImGui::GetIO().DeltaTime=1.f/60.f;
    ImGui::NewFrame();
    ImGui::Begin("Synthetic root");
    ImGui::TextUnformatted("Synthetic fixture only");
    drawRecordingLibrary(app);
    ImGui::End();
    ImGui::Render();
    assert(ImGui::GetDrawData()!=nullptr);
}
static void frames(App& app,int count=24) {
    for(int i=0;i<count;++i) {
        frame(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
static void key(App& app,ImGuiKey key) {
    ImGui::GetIO().AddKeyEvent(key,true);
    frame(app);
    ImGui::GetIO().AddKeyEvent(key,false);
    frame(app);
}
int main(int argc,char** argv) {
    assert(argc==2);
    // Never call App::run: no real account, cameras, configuration load, or playback.
    const std::filesystem::path root=std::filesystem::absolute(argv[1]);
    std::filesystem::create_directories(root);
    snapshot::Frame image{320,180,std::vector<uint8_t>(320*180*4,128)};
    for(size_t i=3;i<image.bgra.size();i+=4) image.bgra[i]=255;
    assert(snapshot::savePng(root,image,"Synthetic A",snapshot::now()).ok());
    assert(snapshot::savePng(root,image,"Synthetic B",snapshot::now()).ok());
    App app;
    auto u=root.u8string();
    app.config().recordingsDir.assign(reinterpret_cast<const char*>(u.data()),u.size());
    HWND w=CreateWindowW(L"STATIC",L"Synthetic renderer",WS_POPUP,0,0,960,640,nullptr,nullptr,nullptr,nullptr);
    std::string err;
    assert(w && app.gpu().initialize(w,err));
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto& io=ImGui::GetIO();
    io.IniFilename=nullptr;
    io.LogFilename=nullptr;
    io.DisplaySize={1920,1080};
    io.BackendFlags|=ImGuiBackendFlags_RendererHasTextures;
    io.Fonts->AddFontDefault();
    for(bool spanish : {false,true}) {
        i18n::spanish=spanish;
        if(spanish) io.DisplaySize={800,600};
        requestRecordingLibrary();
        frames(app,40);
        assert(recordingLibraryOpen() && !recordingGalleryOpen());
        auto* popup=ImGui::FindWindowByName("Local library###RecordingLibrary");
        assert(popup);
        auto* table=ImGui::TableFindByID(popup->GetID("##libraryTable"));
        assert(table && table->ColumnsCount==7);
        // Select a real PNG row using the drawn table geometry.
        const float x=table->Columns[1].MinX+10.f;
        const float y=table->OuterRect.Min.y+ImGui::GetFrameHeight()+16.f;
        io.AddMousePosEvent(x,y);
        frame(app);
        io.AddMouseButtonEvent(0,true);
        frame(app);
        io.AddMouseButtonEvent(0,false);
        frame(app);
        key(app,ImGuiKey_Enter);
        assert(recordingGalleryOpen());
        frames(app,60);
        assert(recordingGalleryReady());
        key(app,ImGuiKey_RightArrow);
        frames(app,60);
        assert(recordingGalleryOpen() && recordingGalleryReady());
        key(app,ImGuiKey_LeftArrow);
        frames(app,60);
        assert(recordingGalleryReady());
        key(app,ImGuiKey_Escape);
        assert(recordingLibraryOpen() && !recordingGalleryOpen());
        key(app,ImGuiKey_Escape);
        assert(!recordingLibraryOpen());
        frames(app,2);
    }
    // Advanced diagnostics require an explicit request, and are reset on exit.
    assert(!cameraTestsOpen());
    requestCameraTests(app);
    assert(cameraTestsOpen() && app.screen()==Screen::Cameras);
    requestCameraManagement(app);
    assert(!cameraTestsOpen() && app.screen()==Screen::Cameras);
    requestCameraTests(app);
    app.setScreen(Screen::Grid);
    maintainCloudPreview(app);
    assert(!cameraTestsOpen());
    ImGui::DestroyContext();
    app.gpu().shutdown();
    DestroyWindow(w);
    std::cout << "Library UI: English/Spanish, PNG selection, full GPU image, arrow navigation, Escape back, advanced camera test isolation. PASS\n";
}
