#include "ui/Views.h"
#include "app/App.h"
#include "app/Theme.h"
#include "media/RecordingLibrary.h"
#include "media/RecordingPreview.h"
#include "media/RecordingGallery.h"
#include "ui/VideoZoom.h"
#include <unordered_map>
#include <format>
#include <wrl/client.h>
#include "ui/Locale.h"

#include <imgui.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <memory>

namespace xv {
namespace {
namespace library = recordingLibrary;
struct CachedPreview {
    recordingPreview::Preview data;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> texture;
    int used = 0;
};
struct PreviewAnswer {
    size_t id;
    uint64_t generation;
    recordingPreview::Preview data;
};
struct GalleryAnswer {
    uint64_t generation;
    recordingPreview::Image image;
};
struct Gallery {
    recordingGallery::Cursor cursor;
    std::future<GalleryAnswer> pending;
    std::shared_ptr<std::atomic_bool> cancel;
    uint64_t generation = 0;
    bool requested = false, failed = false;
    int width = 0, height = 0;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> texture;
    VideoZoom zoom;
};
struct State {
    bool requested = false;
    bool open = false;
    bool rescan = false;
    std::future<library::Scan> pending;
    std::shared_ptr<std::atomic_bool> cancel;
    library::Scan listing;
    std::vector<size_t> rows;
    std::array<char, 256> query{};
    std::array<char, 16> date{};
    int kind = 0;
    int order = 0;
    size_t selected = SIZE_MAX;
    std::string actionError;
    std::future<PreviewAnswer> previewPending;
    std::shared_ptr<std::atomic_bool> previewCancel;
    uint64_t generation = 0;
    std::unordered_map<size_t,CachedPreview> previews;
    Gallery gallery;
};
State& state() { static State s; return s; }
const char* l(const char* es, const char* en) { return i18n::spanish ? es : en; }
const char* popupName() { return l("Biblioteca local###RecordingLibrary", "Local library###RecordingLibrary"); }

void rebuild(State& s) {
    s.rows = library::filter(s.listing, {s.query.data(), s.date.data(),
        static_cast<library::Kind>(s.kind), static_cast<library::Order>(s.order)});
    if (std::find(s.rows.begin(), s.rows.end(), s.selected) == s.rows.end()) s.selected = SIZE_MAX;
}
void resetPreviews(State& s) {
    if (s.previewCancel) s.previewCancel->store(true, std::memory_order_relaxed);
    ++s.generation;
    s.previews.clear();
}
void pollPreview(State& s, App& app) {
    if (!s.open) {
        if (!s.previews.empty()) resetPreviews(s);
    }
    if (!s.previewPending.valid() || s.previewPending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
        auto result = s.previewPending.get();
        if (s.open && result.generation == s.generation && result.id < s.listing.entries.size()) {
            CachedPreview cached;
            cached.data = std::move(result.data);
            cached.used = ImGui::GetFrameCount();
            auto& p = cached.data;
            if (auto* device = app.gpu().device(); device && !p.rgba.empty()) {
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = p.thumbWidth; desc.Height = p.thumbHeight;
                desc.MipLevels = 1; desc.ArraySize = 1; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                desc.SampleDesc.Count = 1; desc.Usage = D3D11_USAGE_IMMUTABLE;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                D3D11_SUBRESOURCE_DATA pixels{p.rgba.data(), UINT(p.thumbWidth*4), 0};
                Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
                if (SUCCEEDED(device->CreateTexture2D(&desc,&pixels,&texture)))
                    device->CreateShaderResourceView(texture.Get(),nullptr,&cached.texture);
            }
            // Only keep the GPU copy and metadata.
            std::vector<uint8_t>().swap(p.rgba);
            if (s.previews.size() >= 96) {
                auto oldest = std::min_element(s.previews.begin(),s.previews.end(),
                    [](const auto& a,const auto& b){return a.second.used < b.second.used;});
                s.previews.erase(oldest);
            }
            s.previews.insert_or_assign(result.id,std::move(cached));
        }
    } catch (...) {}
    s.previewCancel.reset();
}
void startPreview(State& s, size_t id) {
    if (id >= s.listing.entries.size() || s.previewPending.valid() || s.gallery.pending.valid() || s.pending.valid() || s.previews.contains(id)) return;
    try {
        s.previewCancel = std::make_shared<std::atomic_bool>(false);
        s.previewPending = std::async(std::launch::async,
            [root=s.listing.root,relative=s.listing.entries[id].relative,cancel=s.previewCancel,id,generation=s.generation]() {
                return PreviewAnswer{id,generation,recordingPreview::inspect(root,relative,cancel.get())};
            });
    } catch (...) {}
}
std::string duration(int64_t ms) {
    if (ms < 0) return "--";
    const auto sec = ms / 1000;
    return std::format("{:02}:{:02}:{:02}",sec/3600,(sec/60)%60,sec%60);
}

void cancelGalleryJob(Gallery& g) {
    if (g.cancel) g.cancel->store(true,std::memory_order_relaxed);
    ++g.generation;
}
void closeGallery(State& s) {
    auto& g=s.gallery;
    cancelGalleryJob(g);
    g.cursor.close();
    g.requested=false;
    // The texture may already be referenced by this frame. Release in pollGallery.
}
void requestGalleryImage(State& s) {
    auto& g=s.gallery;
    cancelGalleryJob(g);
    g.requested=true;
    g.failed=false;
    g.width=g.height=0;
    g.zoom={};
    // Called before drawing the gallery image.
    g.texture.Reset();
    s.selected=g.cursor.current();
    s.actionError.clear();
}
bool openGallery(State& s) {
    auto& g=s.gallery;
    if (!g.cursor.open(s.listing,s.rows,s.selected)) return false;
    if (s.previewCancel) s.previewCancel->store(true,std::memory_order_relaxed);
    requestGalleryImage(s);
    return true;
}
void pollGallery(State& s,App& app) {
    auto& g=s.gallery;
    if (!s.open || !g.cursor.active()) {
        g.texture.Reset();
    }
    if (g.pending.valid() && g.pending.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
        try {
            auto result=g.pending.get();
            if (s.open && g.cursor.active() && result.generation==g.generation) {
                auto& image=result.image;
                g.width=image.width; g.height=image.height;
                g.failed=true;
                auto* device=app.gpu().device();
                if (device && image.width>0 && image.height>0 && !image.rgba.empty()) {
                    D3D11_TEXTURE2D_DESC desc{};
                    desc.Width=image.width; desc.Height=image.height;
                    desc.MipLevels=1; desc.ArraySize=1; desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
                    desc.SampleDesc.Count=1; desc.Usage=D3D11_USAGE_IMMUTABLE;
                    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA pixels{image.rgba.data(),UINT(image.width*4),0};
                    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
                    if (SUCCEEDED(device->CreateTexture2D(&desc,&pixels,&texture)) &&
                        SUCCEEDED(device->CreateShaderResourceView(texture.Get(),nullptr,&g.texture))) g.failed=false;
                }
            }
        } catch (...) { if (s.open && g.cursor.active() && !g.requested) g.failed=true; }
        g.cancel.reset();
    }
    // Never decode thumbnails and full images concurrently.
    if (!s.open || !g.cursor.active() || !g.requested || g.pending.valid() || s.previewPending.valid() || s.pending.valid()) return;
    g.requested=false;
    const auto id=g.cursor.current();
    if (id>=s.listing.entries.size()) { g.failed=true; return; }
    try {
        g.cancel=std::make_shared<std::atomic_bool>(false);
        g.pending=std::async(std::launch::async,
            [root=s.listing.root,relative=s.listing.entries[id].relative,cancel=g.cancel,generation=g.generation]() {
                return GalleryAnswer{generation,recordingPreview::loadPng(root,relative,cancel.get())};
            });
    } catch (...) { g.failed=true; }
}

void startScan(State& s, const std::filesystem::path& root) {
    closeGallery(s);
    resetPreviews(s);
    if (s.pending.valid()) {
        if (s.cancel) s.cancel->store(true, std::memory_order_relaxed);
        s.rescan = true;
        return;
    }
    s.rescan = false;
    s.selected = SIZE_MAX;
    s.listing = {};
    s.rows.clear();
    s.actionError.clear();
    try {
        s.cancel = std::make_shared<std::atomic_bool>(false);
        s.pending = std::async(std::launch::async, [root, cancel = s.cancel]() {
            return library::scan(root, cancel.get());
        });
    } catch (...) {
        s.listing.status = library::ScanStatus::Unavailable;
    }
}
void poll(State& s, App& app) {
    if (s.pending.valid() && s.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            auto result = s.pending.get();
            if (s.open && !s.rescan) { s.listing = std::move(result); rebuild(s); }
        } catch (...) {
            s.listing.status = library::ScanStatus::Unavailable;
            s.rows.clear();
        }
        s.cancel.reset();
    }
    if (s.open && s.rescan && !s.pending.valid()) startScan(s, app.config().recordingsDirectory());
}
void stopScan(State& s) {
    closeGallery(s);
    if (s.previewCancel) s.previewCancel->store(true, std::memory_order_relaxed);
    ++s.generation;
    s.rescan = false;
    if (s.cancel) s.cancel->store(true, std::memory_order_relaxed);
}
const char* typeName(library::Kind k) {
    switch (k) {
    case library::Kind::Mkv: return "MKV";
    case library::Kind::Mp4: return "MP4";
    case library::Kind::Png: return "PNG";
    default: return "";
    }
}
bool openShell(const std::filesystem::path& path) {
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}
std::filesystem::path checkedFile(App& app, State& s) {
    if (s.selected >= s.listing.entries.size()) return {};
    try {
        const auto root = library::absoluteRoot(app.config().recordingsDirectory());
        if (root == s.listing.root) {
            auto file = library::resolve(root, s.listing.entries[s.selected].relative);
            if (!file.empty()) return file;
        }
    } catch (...) {}
    s.actionError = l("El archivo ya no esta disponible. Actualiza la lista.",
                      "File is no longer available. Refresh the list.");
    return {};
}
void drawGallery(State& s,App& app) {
    auto& g=s.gallery;
    const bool back=ImGui::Button(l("Volver a la lista","Back to list")) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape,false);
    if (back) { closeGallery(s); return; }
    ImGui::SameLine();
    ImGui::BeginDisabled(!g.cursor.previous());
    const bool prev=ImGui::Button(l("Anterior","Previous"));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!g.cursor.next());
    const bool next=ImGui::Button(l("Siguiente","Next"));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%zu / %zu",g.cursor.index+1,g.cursor.ids.size());
    const bool keyPrev=ImGui::IsKeyPressed(ImGuiKey_LeftArrow,false);
    const bool keyNext=ImGui::IsKeyPressed(ImGuiKey_RightArrow,false);
    if (g.cursor.step((prev||keyPrev) ? -1 : (next||keyNext) ? 1 : 0)) requestGalleryImage(s);

    const auto id=g.cursor.current();
    if (id>=s.listing.entries.size()) return;
    const auto& item=s.listing.entries[id];
    ImGui::TextUnformatted(item.name.c_str());
    ImGui::SetItemTooltip("%s",library::utf8(item.relative).c_str());
    if (g.width>0) ImGui::TextDisabled("%dx%d | PNG | %s",g.width,g.height,ui::humanBytes(item.bytes).c_str());
    else ImGui::TextDisabled("PNG | %s",ui::humanBytes(item.bytes).c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%s",item.modified.c_str());
    ImGui::BeginDisabled(!g.texture);
    if (ImGui::Button(l("Ajustar zoom","Fit image"))) g.zoom={};
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(l("Abrir externo","Open externally"))) {
        const auto file=checkedFile(app,s);
        if (!file.empty() && !openShell(file)) s.actionError=l("Windows no pudo abrir el archivo.","Windows could not open the file.");
    }
    ImGui::SameLine();
    if (ImGui::Button(l("Abrir carpeta","Open folder"))) {
        const auto file=checkedFile(app,s);
        if (!file.empty() && !openShell(file.parent_path())) s.actionError=l("Windows no pudo abrir la carpeta.","Windows could not open the folder.");
    }
    ImGui::TextDisabled("%s",l("Rueda: zoom | Arrastrar: mover | Doble clic: ajustar | Flechas: navegar | Esc: volver",
        "Wheel: zoom | Drag: pan | Double-click: fit | Arrows: navigate | Esc: back"));
    if (!s.actionError.empty()) ImGui::TextColored(theme::kFailed,"%s",s.actionError.c_str());
    if (ImGui::BeginChild("##gallery-image",ImVec2(0,0),ImGuiChildFlags_Borders,
                         ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse)) {
        const auto avail=ImGui::GetContentRegionAvail();
        const auto origin=ImGui::GetCursorScreenPos();
        if (g.texture && g.width>0 && g.height>0 && avail.x>0 && avail.y>0) {
            const float scale=std::min({1.f,avail.x/g.width,avail.y/g.height});
            const ImVec2 dims{g.width*scale,g.height*scale};
            const ImVec2 pos{origin.x+(avail.x-dims.x)*.5f,origin.y+(avail.y-dims.y)*.5f};
            ImGui::SetCursorScreenPos(pos);
            ImGui::InvisibleButton("##gallery-pixels",dims);
            const auto crop=g.zoom.update(pos,dims,0.f,ImGui::IsItemHovered());
            ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(g.texture.Get()),
                pos,ImVec2(pos.x+dims.x,pos.y+dims.y),ImVec2(crop.x,crop.y),
                ImVec2(crop.x+crop.span(),crop.y+crop.span()));
            zoomBadge(pos,crop.scale);
        } else {
            const char* message=g.failed ? l("No se pudo cargar la captura. Puedes abrirla externamente.",
                "Could not load capture. You can open it externally.") : l("Cargando captura...","Loading capture...");
            ImGui::TextWrapped("%s",message);
        }
    }
    ImGui::EndChild();
}

void statusLine(const State& s) {
    if (s.pending.valid()) {
        ImGui::TextColored(theme::kPending, "%s", l("Buscando archivos...", "Scanning files..."));
    } else if (s.listing.status == library::ScanStatus::Missing) {
        ImGui::TextDisabled("%s", l("La carpeta de grabaciones todavia no existe.", "Recording folder does not exist yet."));
    } else if (s.listing.status == library::ScanStatus::Unavailable) {
        ImGui::TextColored(theme::kFailed, "%s", l("No se pudo leer la carpeta.", "Could not read the folder."));
    } else {
        ImGui::TextDisabled(l("%zu de %zu archivos", "%zu of %zu files"), s.rows.size(), s.listing.entries.size());
        if (s.listing.limited) {
            ImGui::SameLine();
            ImGui::TextColored(theme::kPending, "%s", l("Limite de exploracion alcanzado", "Scan limit reached"));
        }
        if (s.listing.skipped) {
            ImGui::SameLine();
            ImGui::TextDisabled(l("%zu omitidos", "%zu skipped"), s.listing.skipped);
            ImGui::SetItemTooltip("%s", l("Incluye enlaces, rutas no disponibles o entradas sin permiso.",
                "Includes links, unavailable paths, or inaccessible entries."));
        }
    }
}
}

void requestRecordingLibrary() { state().requested = true; }
bool recordingLibraryOpen() { return state().open || state().requested; }
bool recordingGalleryOpen() { return state().open && state().gallery.cursor.active(); }
bool recordingGalleryReady() { return recordingGalleryOpen() && bool(state().gallery.texture); }

void drawRecordingLibrary(App& app) {
    auto& s = state();
    poll(s, app);
    pollPreview(s, app);
    pollGallery(s, app);
    if (s.requested) {
        s.requested = false;
        s.open = true;
        ImGui::OpenPopup(popupName());
        startScan(s, app.config().recordingsDirectory());
    }
    if (!s.open) return;
    const auto* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x * .94f, 1150.f),
        std::min(vp->WorkSize.y * .90f, 720.f)), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(.5f,.5f));
    if (!ImGui::BeginPopupModal(popupName(), &s.open, ImGuiWindowFlags_NoSavedSettings)) {
        if (!s.open || !ImGui::IsPopupOpen(popupName())) { s.open = false; stopScan(s); }
        return;
    }

    if (s.gallery.cursor.active()) {
        drawGallery(s,app);
        ImGui::EndPopup();
        if (!s.open) stopScan(s);
        return;
    }

    const float width = ImGui::GetContentRegionAvail().x;
    const float em = ImGui::GetFontSize();
    const float dateWidth = 10.5f * em;
    const float kindWidth = 7.f * em;
    const float orderWidth = 10.f * em;
    const float searchWidth = std::max(12.f * em, width * .35f);
    const bool compact = width < searchWidth + dateWidth + kindWidth + orderWidth + 4.f * ImGui::GetStyle().ItemSpacing.x;
    bool changed = false;
    ImGui::SetNextItemWidth(compact ? width : searchWidth);
    changed |= ImGui::InputTextWithHint("##librarySearch", l("Buscar archivo o camara", "Find file or camera"), s.query.data(), s.query.size());
    if (!compact) ImGui::SameLine();
    ImGui::SetNextItemWidth(std::min(width, dateWidth));
    changed |= ImGui::InputTextWithHint("##libraryDate", "YYYY-MM-DD", s.date.data(), s.date.size());
    ImGui::SetItemTooltip("%s", l("Fecha de modificacion local (tambien admite AAAA-MM).", "Local modified date (also accepts YYYY-MM)."));
    if (width > dateWidth + kindWidth + 2.f * ImGui::GetStyle().ItemSpacing.x) ImGui::SameLine();
    const char* kinds[] = {l("Todos", "All"), "MKV", "MP4", "PNG"};
    ImGui::SetNextItemWidth(std::min(width, kindWidth));
    changed |= ImGui::Combo("##libraryKind", &s.kind, kinds, IM_ARRAYSIZE(kinds));
    if (width > dateWidth + kindWidth + orderWidth + 3.f * ImGui::GetStyle().ItemSpacing.x) ImGui::SameLine();
    const char* orders[] = {l("Recientes", "Newest"), l("Antiguos", "Oldest"), l("Nombre", "Name"), l("Tamano", "Largest")};
    ImGui::SetNextItemWidth(std::min(width, orderWidth));
    changed |= ImGui::Combo("##libraryOrder", &s.order, orders, IM_ARRAYSIZE(orders));
    if (changed) rebuild(s);
    ImGui::BeginDisabled(s.pending.valid());
    const bool refresh = ImGui::Button(l("Actualizar", "Refresh"));
    ImGui::EndDisabled();
    if (refresh) startScan(s, app.config().recordingsDirectory());
    ImGui::SameLine();
    if (ImGui::Button(l("Abrir carpeta de grabaciones", "Open recordings folder"))) app.openRecordingsFolder();
    if (!compact) ImGui::SameLine();
    statusLine(s);

    if (!s.pending.valid() && s.listing.status == library::ScanStatus::Ready) {
        ImGui::TextDisabled(l("Videos indexados: %s  |  Capturas: %s", "Indexed videos: %s  |  Captures: %s"),
            ui::humanBytes(s.listing.videoBytes).c_str(), ui::humanBytes(s.listing.pngBytes).c_str());
        if (s.listing.diskKnown) {
            if (!compact) ImGui::SameLine();
            ImGui::TextDisabled(l("Disco libre: %s / %s", "Disk available: %s / %s"),
                ui::humanBytes(s.listing.diskFree).c_str(), ui::humanBytes(s.listing.diskTotal).c_str());
        }
        ImGui::SetItemTooltip("%s",l("Totales al actualizar; el indice puede ser parcial.", "Totals at refresh; the index may be partial."));
    }
    const float thumbWidth = 10.f * em;
    const float thumbHeight = thumbWidth * 9.f/16.f;
    size_t candidate = SIZE_MAX;
    bool enterGallery = false;

    const float reserve = (compact ? 4.f : 3.f) * ImGui::GetFrameHeightWithSpacing();
    const float height = std::max(80.f, ImGui::GetContentRegionAvail().y - reserve);
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##libraryTable", 7, flags, ImVec2(0, height), std::max(width, 76.f * em))) {
        ImGui::TableSetupColumn(l("Miniatura", "Preview"), ImGuiTableColumnFlags_WidthFixed, thumbWidth+4.f);
        ImGui::TableSetupColumn(l("Archivo", "File"), ImGuiTableColumnFlags_WidthStretch, 3.3f);
        ImGui::TableSetupColumn(l("Carpeta", "Folder"), ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn(l("Modificado", "Modified"), ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("9999-99-99 99:99:99").x + 14.f);
        ImGui::TableSetupColumn(l("Tipo", "Type"), ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("MKV").x + 12.f);
        ImGui::TableSetupColumn(l("Tamano", "Size"), ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("999.9 MB").x + 18.f);
        ImGui::TableSetupColumn(l("Datos / duracion", "Details / duration"), ImGuiTableColumnFlags_WidthFixed, 13.f*em);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(s.rows.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                size_t id = s.rows[size_t(row)];
                const auto& item = s.listing.entries[id];
                ImGui::PushID(static_cast<int>(id));
                ImGui::TableNextRow(0,thumbHeight+2.f*ImGui::GetStyle().CellPadding.y);
                ImGui::TableSetColumnIndex(0);
                auto found = s.previews.find(id);
                if (found != s.previews.end()) found->second.used = ImGui::GetFrameCount();
                if (found != s.previews.end() && found->second.texture) {
                    const auto& p = found->second.data;
                    const float scale = std::min(thumbWidth/p.thumbWidth,thumbHeight/p.thumbHeight);
                    const auto origin = ImGui::GetCursorScreenPos();
                    const auto dims = ImVec2(p.thumbWidth*scale,p.thumbHeight*scale);
                    ImGui::Dummy(ImVec2(thumbWidth,thumbHeight));
                    ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(found->second.texture.Get()),
                        ImVec2(origin.x+(thumbWidth-dims.x)*.5f,origin.y+(thumbHeight-dims.y)*.5f),
                        ImVec2(origin.x+(thumbWidth+dims.x)*.5f,origin.y+(thumbHeight+dims.y)*.5f));
                } else {
                    ImGui::TextDisabled("%s", found == s.previews.end()
                        ? l("Pendiente...", "Pending...") : l("Sin miniatura", "No preview"));
                    ImGui::Dummy(ImVec2(thumbWidth,std::max(0.f,thumbHeight-ImGui::GetTextLineHeightWithSpacing())));
                    if (found == s.previews.end() && (candidate == SIZE_MAX || id == s.selected)) candidate = id;
                }
                ImGui::TableSetColumnIndex(1);
                // Keep a filename with ImGui's marker syntax visible, without letting it change the ID.
                std::string display = item.name;
                for (size_t pos=0; (pos=display.find("##",pos)) != std::string::npos; pos+=3) display.replace(pos,2,"# #");
                if (ImGui::Selectable(display.c_str(), id == s.selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0,thumbHeight))) {
                    s.selected = id;
                    s.actionError.clear();
                    if (item.kind==library::Kind::Png && ImGui::IsMouseDoubleClicked(0)) enterGallery=true;
                }
                ImGui::SetItemTooltip("%s", library::utf8(item.relative).c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(item.folder.empty() ? "." : item.folder.c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(item.modified.empty() ? "--" : item.modified.c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::TextUnformatted(typeName(item.kind));
                ImGui::TableSetColumnIndex(5);
                ImGui::TextUnformatted(ui::humanBytes(item.bytes).c_str());
                ImGui::TableSetColumnIndex(6);
                if (found != s.previews.end()) {
                    const auto& p = found->second.data;
                    if (p.width > 0) ImGui::Text("%dx%d",p.width,p.height);
                    else ImGui::TextDisabled("--");
                    if (!p.codec.empty()) {
                        if (p.videoTracks > 1) ImGui::Text("%s (%d %s)",p.codec.c_str(),p.videoTracks,l("videos","tracks"));
                        else ImGui::TextUnformatted(p.codec.c_str());
                    }
                    if (library::isVideo(item.kind)) ImGui::TextUnformatted(duration(p.durationMs).c_str());
                } else ImGui::TextDisabled("--");

                ImGui::PopID();
            }
        }
        ImGui::EndTable();
        startPreview(s,candidate);
    }

    const bool selected = !s.pending.valid() && s.selected < s.listing.entries.size();
    const bool video = selected && library::isVideo(s.listing.entries[s.selected].kind);
    const bool png = selected && s.listing.entries[s.selected].kind == library::Kind::Png;
    bool play = false;
    ImGui::BeginDisabled(!video);
    play = ImGui::Button(l("Reproducir aqui", "Play here"));
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", l("El reproductor interno suspende el directo y avisa si hay grabaciones activas.",
        "The built-in player suspends live video and warns if recording is active."));
    ImGui::SameLine();
    ImGui::BeginDisabled(!png);
    if (ImGui::Button(l("Ver captura","View capture"))) enterGallery=true;
    ImGui::EndDisabled();
    if (!compact) ImGui::SameLine();
    ImGui::BeginDisabled(!selected);
    const bool external = ImGui::Button(l("Abrir externo", "Open externally"));
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", l("Abre el archivo en la aplicacion predeterminada de Windows, sin detener el directo.",
        "Open the file in the Windows default app without stopping live video."));
    if (!compact) ImGui::SameLine();
    ImGui::BeginDisabled(!selected);
    const bool parent = ImGui::Button(l("Abrir carpeta del archivo", "Open containing folder"));
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool close = ImGui::Button(l("Cerrar", "Close")) ||
        (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false));
    if (external || parent) {
        auto file = checkedFile(app, s);
        if (!file.empty()) {
            s.actionError.clear();
            if (!openShell(parent ? file.parent_path() : file))
                s.actionError = l("Windows no pudo abrir el archivo o carpeta.", "Windows could not open the file or folder.");
        }
    }
    std::filesystem::path toPlay;
    if (play && video) toPlay = checkedFile(app, s);
    if (!s.actionError.empty()) ImGui::TextColored(theme::kFailed, "%s", s.actionError.c_str());
    else if (!s.pending.valid() && s.rows.empty() && s.listing.status == library::ScanStatus::Ready)
        ImGui::TextDisabled("%s", l("No hay archivos que coincidan.", "No matching files."));
    if (!close && toPlay.empty() && png && (enterGallery ||
        (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Enter,false)))) openGallery(s);
    if (close || !toPlay.empty()) {
        ImGui::CloseCurrentPopup();
        s.open = false;
        stopScan(s);
    }
    ImGui::EndPopup();
    if (!s.open) stopScan(s);
    if (!toPlay.empty()) {
        // A cancelled warning (e.g. active global recording) returns to the library.
        if (!app.openRecordingFile(toPlay)) s.requested = true;
    }
}
}
