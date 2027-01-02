#include "render/TileFootprint.h"
#include "ui/Views.h"
#include "ui/SnapshotUi.h"
#include "ui/VideoZoom.h"
#include "ui/ReceiveRate.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <unordered_map>
#include <format>

#include "app/App.h"
#include "app/Theme.h"
#include "ui/Locale.h"
#include "ui/CwPanorama.h"
#include "ui/Mosaic.h"
#include "ui/SavedViews.h"

namespace xv {

namespace ui {

void centeredNote(const char* text, float regionWidth, float regionHeight) {
    const ImVec2 size = ImGui::CalcTextSize(i18n::tr(text));
    const ImVec2 origin = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(origin.x + (regionWidth - size.x) * 0.5f,
                               origin.y + (regionHeight - size.y) * 0.5f));
    ImGui::TextColored(theme::kMuted, "%s", i18n::tr(text));
}

void statusBadge(const char* label, int state) {
    ImVec4 color = theme::kMuted;
    switch (static_cast<StreamState>(state)) {
    case StreamState::Streaming: color = theme::kLive; break;
    case StreamState::Connecting:
    case StreamState::Reconnecting: color = theme::kPending; break;
    case StreamState::Failed: color = theme::kFailed; break;
    case StreamState::Idle: break;
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const float radius = ImGui::GetTextLineHeight() * 0.28f;
    const float centerY = position.y + ImGui::GetTextLineHeight() * 0.5f;

    draw->AddCircleFilled(ImVec2(position.x + radius, centerY), radius, ImGui::ColorConvertFloat4ToU32(color));

    ImGui::Dummy(ImVec2(radius * 2.0f + 6.0f, ImGui::GetTextLineHeight()));
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::TextColored(color, "%s", label);
}

std::string humanBytes(unsigned long long bytes) {
    constexpr const char* kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(kUnits)) {
        value /= 1024.0;
        ++unit;
    }
    return unit == 0 ? std::format("{} {}", bytes, kUnits[unit])
                     : std::format("{:.1f} {}", value, kUnits[unit]);
}

} // namespace ui

namespace {


constexpr char kCameraTilePayload[] = "XiaomiViewerCameraTile";

struct GridRate {
    const StreamWorker* worker = nullptr;
    std::string protocol;
    ui::ReceiveRate rate;
    int seen = 0;
};
std::unordered_map<const CameraStream*, GridRate> receiveRates;

void sampleGridRates(App& app) {
    const auto now = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int frame = ImGui::GetFrameCount();
    for (const auto& stream : app.streams()) {
        auto& sample = receiveRates[stream.get()];
        const auto st = stream->worker ? stream->worker->status() : StreamWorker::Status{};
        if (sample.worker != stream->worker.get() || sample.protocol != st.protocol) {
            sample.rate = {};
            sample.worker = stream->worker.get();
            sample.protocol = st.protocol;
        }
        sample.rate.observe(st.bytesReceived, now, stream->worker && st.state == StreamState::Streaming);
        sample.seen = frame;
    }
    std::erase_if(receiveRates, [frame](const auto& item) { return item.second.seen != frame; });
}

std::optional<double> gridRate(const CameraStream& stream) {
    if (const auto it = receiveRates.find(&stream); it != receiveRates.end())
        return it->second.rate.kbps;
    return {};
}


void useMipSampler(const ImDrawList*, const ImDrawCmd* command) {
    auto* renderState =
        static_cast<ImGui_ImplDX11_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState);
    auto* sampler = static_cast<ID3D11SamplerState*>(command->UserCallbackData);
    if (renderState != nullptr && sampler != nullptr) {
        renderState->DeviceContext->PSSetSamplers(0, 1, &sampler);
    }
}

// Chooses a tile grid. Auto keeps tiles as close to square as it can, which is
// what suits 16:9 video in a landscape window.
void gridDimensions(GridLayout layout, size_t count, int& columns, int& rows) {
    switch (layout) {
    case GridLayout::One:
        columns = rows = 1;
        return;
    case GridLayout::TwoByTwo:
        columns = rows = 2;
        return;
    case GridLayout::ThreeByThree:
        columns = rows = 3;
        return;
    case GridLayout::OneByTwo:
        columns = 2;
        rows = 1;
        return;
    case GridLayout::TwoByOne:
        columns = 1;
        rows = 2;
        return;
    case GridLayout::Auto:
        break;
    }

    if (count <= 1) {
        columns = rows = 1;
        return;
    }
    columns = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(count))));
    rows = static_cast<int>(std::ceil(static_cast<double>(count) / columns));
}

// Fits `contentWidth` x `contentHeight` inside the box while preserving aspect,
// returning the drawn size and the offset that centres it.
void letterbox(float boxWidth, float boxHeight, float contentWidth, float contentHeight,
               ImVec2& size, ImVec2& offset) {
    if (contentWidth <= 0.0f || contentHeight <= 0.0f) {
        size = ImVec2(boxWidth, boxHeight);
        offset = ImVec2(0, 0);
        return;
    }

    const float scale = std::min(boxWidth / contentWidth, boxHeight / contentHeight);
    size = ImVec2(contentWidth * scale, contentHeight * scale);
    offset = ImVec2((boxWidth - size.x) * 0.5f, (boxHeight - size.y) * 0.5f);
}

CameraStream* cwPeer(App& app,const CameraConfig& c) {
    if (wide::supported(c)) for (auto& s : app.streams()) {
        if (s->config.did == c.did && (s->config.channel=="1") != (c.channel=="1") &&
            s->worker && s->config.enabled) return s.get();
    }
    return nullptr;
}

void drawTile(App& app, size_t index, CameraStream& stream, ImVec2 size, bool focused, bool merged=false) {
    ImGui::PushID(static_cast<int>(index));
    const bool reorderEnabled = ImGui::GetIO().KeyAlt;

    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kTileBackground);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, focused ? 2.0f : 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Border, focused ? theme::kAccent
                                                   : ImGui::GetStyleColorVec4(ImGuiCol_Border));

    if (ImGui::BeginChild("##tile", size, ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        const ImVec2 tileOrigin = ImGui::GetCursorScreenPos();
        const ImVec2 available = ImGui::GetContentRegionAvail();

        auto* peer=(merged || app.fullscreenTile()) ? cwPeer(app,stream.config) : nullptr;
        bool panorama=peer && wide::settings(stream.config).enabled;
        TileFootprint footprint(available.x*(panorama?.5f:1.f),available.y-26.f);
        // Pull whatever the decoder produced since the last frame.
        if (stream.worker) {
            stream.worker->present(app.gpu(), stream.texture);
        }

        const StreamWorker::Status status =
            stream.worker ? stream.worker->status() : StreamWorker::Status{};

        constexpr float kFooterHeight = 26.0f;
        const float videoHeight = std::max(available.y - kFooterHeight, 1.0f);
        bool zoomActive = false, zoomReset = false;

        if (panorama) peer->worker->present(app.gpu(),peer->texture);
        const bool online=drawCloudTile(app,stream,status.state==StreamState::Streaming,available.x,videoHeight);
        if (online) {
            // The cloud player has rendered the tile.
        } else if (panorama && stream.texture.ready() && peer->texture.ready() &&
            status.state==StreamState::Streaming && peer->worker->status().state==StreamState::Streaming) {
            wide::draw(app,stream.config,stream.texture,peer->texture,{available.x,videoHeight},
                       true,zoomActive,zoomReset,useMipSampler);
        } else if (stream.texture.ready()) {
            ImVec2 drawSize;
            ImVec2 offset;
            letterbox(available.x, videoHeight, static_cast<float>(stream.texture.width()),
                      static_cast<float>(stream.texture.height()), drawSize, offset);

            const ImVec2 imageOrigin(tileOrigin.x + offset.x, tileOrigin.y + offset.y);
            const ImVec2 imageEnd(imageOrigin.x + drawSize.x, imageOrigin.y + drawSize.y);
            const bool imageHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                ImGui::IsMouseHoveringRect(imageOrigin, imageEnd);
            if (imageHovered && ImGui::IsMouseClicked(1)) app.setSelected(static_cast<int>(index));
            const auto crop = videoZoom("grid/" + stream.config.did + "/" + stream.config.channel,
                imageOrigin, drawSize, app.config().liveViewZoom, imageHovered, zoomReset);
            zoomActive = crop.scale > 1.f;
            const ImVec2 uv0(crop.x, crop.y), uv1(crop.x + crop.span(), crop.y + crop.span());

            ImGui::SetCursorScreenPos(imageOrigin);
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            drawList->AddCallback(useMipSampler, app.gpu().mipSampler());
            ImGui::Image(reinterpret_cast<ImTextureID>(stream.texture.view()), drawSize, uv0, uv1);
            drawList->AddCallback(ImGui::GetPlatformIO().DrawCallback_ResetRenderState, nullptr);
            zoomBadge(imageOrigin, crop.scale);
        } else {
            const char* note = !stream.config.enabled ? i18n::tr("Disabled")
                               : status.state == StreamState::Failed
                                   ? i18n::tr("Not connected")
                                   : i18n::tr("Connecting...");
            ImGui::Dummy(ImVec2(available.x, 0));
            ui::centeredNote(note, available.x, videoHeight);
        }

        // The whole video area is a click target for focusing this tile, and a
        // double click toggles fullscreen the way a video player would.
        ImGui::SetCursorScreenPos(tileOrigin);
        ImGui::InvisibleButton("##focus", ImVec2(available.x, videoHeight),
                               ImGuiButtonFlags_MouseButtonLeft);
        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(zoomActive ? ImGuiMouseCursor_ResizeAll
                                             : reorderEnabled ? ImGuiMouseCursor_Hand
                                                               : ImGuiMouseCursor_Arrow);
        }
        if (ImGui::IsItemClicked()) {
            app.setSelected(static_cast<int>(index));
        }
        if (!zoomReset && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            app.setSelected(static_cast<int>(index));
            app.setFullscreenTile(!app.fullscreenTile());
        }
        if (reorderEnabled && ImGui::BeginDragDropSource()) {
            const int sourceIndex = static_cast<int>(index);
            ImGui::SetDragDropPayload(kCameraTilePayload, &sourceIndex, sizeof(sourceIndex));
            ImGui::TextUnformatted(stream.config.label().c_str());
            ImGui::EndDragDropSource();
        }

        // Footer: measured media throughput has priority at narrow tile widths.
        const auto label = panorama ? std::string(i18n::spanish ? "CW100 Dual · Panorámica" : "CW100 Dual · Panorama")
                                    : stream.config.label();
        std::string detail, rateText, resolution;
        const auto peerStatus = panorama ? peer->worker->status() : StreamWorker::Status{};
        const bool streaming = status.state == StreamState::Streaming;
        if (streaming) {
            auto rate = gridRate(stream);
            if (panorama) {
                const auto second = gridRate(*peer);
                if (rate && second) *rate += *second; else rate.reset();
            }
            rateText = rate ? std::format("{:.0f} KB/s", *rate) : "-- KB/s";
            if (status.width > 0) resolution = std::format("{}x{}", status.width, status.height);
            detail = rateText;
            if (!resolution.empty()) detail += "  " + resolution;
            detail += "  " + ui::humanBytes(status.bytesReceived + (panorama ? peerStatus.bytesReceived : 0));
        } else {
            detail = status.message;
        }
        if(online) detail="LAN: "+detail;

        // A recording has to be visible on a tile nobody is looking at, because
        // that is exactly when it is forgotten about. The same goes for which
        // camera the sound is coming from, which is otherwise a guess.
        std::string recording;
        if (status.recording) {
            const auto seconds = status.recordedMs / 1000;
            recording = std::format("REC {}:{:02}", seconds / 60, seconds % 60);
        }
        if (app.globallyRecording(stream)) {
            const GlobalRecorder::Status global = app.globalRecordingStatus();
            std::string all;
            if (global.state == GlobalRecorder::State::Preparing) {
                all = "ALL STARTING";
            } else {
                const auto seconds = global.durationMs / 1000;
                all = std::format("ALL REC {}:{:02}", seconds / 60, seconds % 60);
            }
            recording = recording.empty() ? all : std::format("{}  {}", recording, all);
        }

        if (panorama) {
            const auto ps=peer->worker->status();
            if (ps.recording || app.globallyRecording(*peer))
                recording += peer->config.channel=="1" ? "  REC L2" : "  REC L1";
            if (ps.audible && !status.audible) detail = "AUDIO " + detail;
        }
        const char* audible = status.audible ? i18n::tr("AUDIO") : "";

        constexpr float kGap = 10.0f;
        const float recordingWidth =
            recording.empty() ? 0.0f : ImGui::CalcTextSize(recording.c_str()).x + kGap;
        const float audibleWidth =
            status.audible ? ImGui::CalcTextSize(audible).x + kGap : 0.0f;
        const auto fullDetail = detail;
        const float labelWidth = ImGui::CalcTextSize(label.c_str()).x + 42.f;
        const float detailBudget = available.x - std::min(labelWidth, available.x * .50f)
            - recordingWidth - audibleWidth - 28.f;
        if (streaming && ImGui::CalcTextSize(detail.c_str()).x > detailBudget) {
            const std::string prefix = (panorama && peerStatus.audible && !status.audible ? "AUDIO " : "") +
                                       std::string(online ? "LAN: " : "");
            detail = prefix + rateText;
            if (!resolution.empty() && ImGui::CalcTextSize((detail + "  " + resolution).c_str()).x <= detailBudget)
                detail += "  " + resolution;
        }
        const float detailWidth = detail.empty() ? 0.0f : ImGui::CalcTextSize(detail.c_str()).x;
        const float footerY = tileOrigin.y + videoHeight + 4.0f;
        const float labelX = tileOrigin.x + 8.0f;
        const float rightX = tileOrigin.x + available.x - detailWidth - recordingWidth - audibleWidth - 8.0f;
        ImGui::SetCursorScreenPos(ImVec2(labelX, footerY));
        ImGui::PushClipRect(ImVec2(labelX, footerY),
            ImVec2(std::max(labelX, rightX - kGap), footerY + ImGui::GetTextLineHeight() + 4.f), true);
        ImGui::BeginGroup();
        if(online) ImGui::TextColored(theme::kAccent,"HLS | %s",label.c_str());
        else if (status.protocol == "cs2-relay" && status.state == StreamState::Streaming)
            ImGui::TextColored(theme::kLive,"CS2 | %s",label.c_str());
        else if (stream.config.connection == "auto" && status.state == StreamState::Streaming)
            ImGui::TextColored(theme::kLive,"LAN | %s",label.c_str());
        else ui::statusBadge(label.c_str(), static_cast<int>(status.state));
        ImGui::EndGroup();
        ImGui::PopClipRect();
        ImGui::SetItemTooltip("%s", label.c_str());

        if (!detail.empty() || !recording.empty() || status.audible) {

            ImGui::SetCursorScreenPos(ImVec2(tileOrigin.x + available.x - detailWidth -
                                                 recordingWidth - audibleWidth - 8.0f,
                                             tileOrigin.y + videoHeight + 4.0f));

            if (status.audible) {
                ImGui::TextColored(theme::kAccent, "%s", audible);
                ImGui::SetItemTooltip(i18n::tr("This is the camera you are hearing"));
                if (!recording.empty() || !detail.empty()) {
                    ImGui::SameLine(0.0f, kGap);
                }
            }
            if (!recording.empty()) {
                ImGui::TextColored(theme::kFailed, "%s", recording.c_str());
                if (!detail.empty()) {
                    ImGui::SameLine(0.0f, kGap);
                }
            }
            if (!detail.empty()) {
                ImGui::TextColored(theme::kMuted, "%s", detail.c_str());
                if (streaming) ImGui::SetItemTooltip("%s\n%s", fullDetail.c_str(),
                    i18n::spanish ? "Datos multimedia recibidos (media 2 s; 1 KB = 1024 B). No incluye cabeceras de red."
                                  : "Received media payload (2 s average; 1 KB = 1024 B). Excludes network overhead.");
            }
        }

        // The pad belongs to the focused tile only, so it does not clutter the
        // grid or leave ambiguity about which camera it would act on. Every
        // camera gets one: a lens with no motor behind it still has an alarm, a
        // light and a recording to start, and the pad leaves out the arrows.
        if (!online && focused && stream.texture.ready() && app.showCameraControls()) {
            drawPtzOverlay(app, stream, tileOrigin.x, tileOrigin.y, available.x, videoHeight);
        }
    }
    ImGui::EndChild();

    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kCameraTilePayload);
            payload != nullptr && payload->DataSize == sizeof(int)) {
            const int sourceIndex = *static_cast<const int*>(payload->Data);
            if (sourceIndex >= 0) {
                app.moveCamera(static_cast<size_t>(sourceIndex), index);
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (reorderEnabled && ImGui::IsItemHovered()) {
        ImGui::SetItemTooltip(i18n::tr("Drag to change camera order"));
    }

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
    ImGui::PopID();
}

// Keys the grid answers to.
//
// `reachable` is how many tiles Tab can land on, which is what is on screen: in a
// fixed layout too small for the camera list the ones that do not fit are not
// drawn, and selecting a camera nobody can see would leave the pad pointing at
// nothing. In the focused view every camera is reachable, because the selected
// one is the one being shown.
void handleKeys(App& app, const std::vector<mosaic::Tile>& tiles, int reachable) {
    ImGuiIO& io = ImGui::GetIO();

    // A field collecting keystrokes, or an open dropdown, is a better claim on
    // these keys than the camera is.
    if (io.WantTextInput ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        return;
    }

    auto& streams = app.streams();
    const int selected = app.selected();

    // Escape is handled in App::handleGlobalKeys, alongside the window-level
    // fullscreen it has to take priority over.
    if (ImGui::IsKeyPressed(ImGuiKey_F)) {
        app.setFullscreenTile(!app.fullscreenTile());
    }
    if (ImGui::IsKeyPressed(ImGuiKey_C)) {
        app.setShowCameraControls(!app.showCameraControls());
    }
    if (!io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_R)) {
        app.toggleRecording(*streams[static_cast<size_t>(selected)]);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_A)) {
        app.toggleListening(*streams[static_cast<size_t>(selected)]);
    }

    // Tab moves to the next camera, shift-Tab to the previous one, both wrapping
    // around. Nothing to move to is not worth acting on.
    if (ImGui::IsKeyPressed(ImGuiKey_Tab) && reachable > 1) {
        app.setSelected(mosaic::cycle(tiles,reachable,selected,io.KeyShift));
    }

    // The arrow keys point the selected camera, the same hold-to-move way the
    // pad's arrows do: the worker repeats a step for as long as the hold is
    // renewed, which is every frame a key is down.
    //
    // Which camera is being turned is remembered by index rather than by pointer,
    // because reconnecting rebuilds the tiles and a pointer taken before that
    // would outlive its stream.
    static int turning = -1;

    const char* direction = nullptr;
    if (ImGui::IsKeyDown(ImGuiKey_UpArrow)) {
        direction = "up";
    } else if (ImGui::IsKeyDown(ImGuiKey_DownArrow)) {
        direction = "down";
    } else if (ImGui::IsKeyDown(ImGuiKey_LeftArrow)) {
        direction = "left";
    } else if (ImGui::IsKeyDown(ImGuiKey_RightArrow)) {
        direction = "right";
    }

    const int wanted = app.selected(); // Tab may have just moved it
    const bool movable = wanted >= 0 && wanted < static_cast<int>(streams.size()) &&
                         streams[static_cast<size_t>(wanted)]->config.motorised() &&
                         streams[static_cast<size_t>(wanted)]->worker &&
                         streams[static_cast<size_t>(wanted)]->worker->status().protocol != "cs2-relay";

    // Let go of the camera that was turning as soon as the keys stop asking for
    // it, or the moment Tab moves on to another one.
    if (turning >= 0 && (direction == nullptr || turning != wanted || !movable)) {
        if (turning < static_cast<int>(streams.size()) && streams[static_cast<size_t>(turning)]->worker) {
            streams[static_cast<size_t>(turning)]->worker->releasePtz();
        }
        turning = -1;
    }

    if (direction != nullptr && movable) {
        if (StreamWorker* worker = streams[static_cast<size_t>(wanted)]->worker.get()) {
            worker->holdPtz(direction);
            turning = wanted;
        }
    }
}

static void savedViews(App& app) {
    const bool es=i18n::spanish;
    static int confirm=-1;
    static std::string message;
    if(ImGui::Button(es?"Vistas":"Views")) {
        confirm=-1;
        message.clear();
        ImGui::OpenPopup("##saved-views");
    }
    if(!ImGui::BeginPopup("##saved-views")) return;
    auto& cfg=app.config();
    auto& streams=app.streams();
    const bool ready=!streams.empty() && streams.size()==cfg.cameras.size();
    ImGui::TextDisabled("%s",es?"Alt + arrastrar para ordenar":"Alt + drag to reorder");
    ImGui::Separator();
    for(int i=1;i<=3;++i) {
        ImGui::PushID(i);
        auto path=AppConfig::directory()/std::format(L"grid-view-{}.json",i);
        std::error_code ec;
        bool exists=std::filesystem::exists(path,ec);
        ImGui::Text(es?"Vista %d":"View %d",i);
        ImGui::SameLine();
        ImGui::BeginDisabled(!ready || !exists || app.globalRecordingActive());
        if(ImGui::Button(es?"Cargar":"Load")) {
            confirm=-1;
            auto j=saved::read(path);
            auto p=saved::resolve(j,cfg.cameras);
            if(p.order.empty()) {
                message=es?"Vista no válida o sin cámaras comunes":"Invalid view or no matching cameras";
            } else {
                auto next=cfg;
                for(size_t n=0;n<p.order.size();++n) next.cameras[n]=cfg.cameras[p.order[n]];
                next.layout=p.layout;
                std::vector<std::unique_ptr<CameraStream>> reordered;
                reordered.reserve(streams.size());
                if(next.save()) {
                    for(auto n:p.order) reordered.push_back(std::move(streams[n]));
                    streams.swap(reordered);
                    cfg.cameras.swap(next.cameras);
                    cfg.layout=p.layout;
                    app.setSelected(p.selected);
                    app.setFullscreenTile(p.focus);
                    for(const auto& c:cfg.cameras) if(wide::supported(c) && j.contains("panorama") &&
                        j["panorama"].is_object() && j["panorama"].contains(c.did) &&
                        j["panorama"][c.did].is_boolean()) {
                        auto& s=wide::settings(c);
                        bool enabled=j["panorama"][c.did].get<bool>();
                        if(s.enabled!=enabled) { s.enabled=enabled; wide::save(c,s); }
                    }
                    ImGui::CloseCurrentPopup();
                } else message=es?"No se pudo guardar la configuración":"Cannot save configuration";
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!ready);
        if(ImGui::Button(confirm==i ? (es?"Confirmar":"Confirm") :
                         exists ? (es?"Reemplazar":"Replace") : (es?"Guardar":"Save"))) {
            if(exists && confirm!=i) {
                confirm=i;
                message=es?"Pulsa Confirmar para sobrescribir":"Press Confirm to overwrite";
            } else {
                auto j=saved::snapshot(cfg.cameras,cfg.layout,app.selected(),app.fullscreenTile());
                for(const auto& c:cfg.cameras) if(wide::supported(c))
                    j["panorama"][c.did]=wide::settings(c).enabled;
                message=saved::write(path,j) ? (es?"Vista guardada":"View saved") :
                    (es?"Error al guardar":"Save failed");
                confirm=-1;
            }
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    if(app.globalRecordingActive()) ImGui::TextDisabled("%s",es?"Carga bloqueada durante REC global":"Loading disabled during global REC");
    if(!message.empty()) ImGui::TextUnformatted(message.c_str());
    ImGui::EndPopup();
}

void drawToolbar(App& app) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 8));
    if (ImGui::BeginChild("##toolbar", ImVec2(0, 0),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders)) {
        ImGui::TextColored(theme::kMuted, i18n::tr("Layout"));
        ImGui::SameLine();

        // Listed by size rather than by the number each is saved as.
        constexpr GridLayout kLayouts[] = {GridLayout::One,      GridLayout::OneByTwo,
                                           GridLayout::TwoByOne, GridLayout::TwoByTwo,
                                           GridLayout::ThreeByThree, GridLayout::Auto};
        const char* kLayoutNames[] = {i18n::tr("Single"), i18n::tr("1 x 2 (side by side)"),
                                      i18n::tr("2 x 1 (stacked)"), "2 x 2", "3 x 3",
                                      i18n::tr("Auto")};
        int layout = 0;
        for (int i = 0; i < IM_ARRAYSIZE(kLayouts); ++i) {
            if (kLayouts[i] == app.config().layout) {
                layout = i;
            }
        }
        ImGui::SetNextItemWidth(150.0f);
        if (ImGui::Combo("##layout", &layout, kLayoutNames, IM_ARRAYSIZE(kLayoutNames))) {
            app.config().layout = kLayouts[layout];
            app.config().save();
        }
        ImGui::SameLine();
        savedViews(app);

        ImGui::SameLine();
        ImGui::Dummy(ImVec2(12, 0));
        ImGui::SameLine();

        bool fullscreen = app.fullscreenTile();
        if (ImGui::Checkbox(i18n::tr("Focus one tile"), &fullscreen)) {
            app.setFullscreenTile(fullscreen);
        }
        ImGui::SetItemTooltip(i18n::tr("Show only the selected camera. Double-clicking a tile does the same."));

        ImGui::SameLine();
        ImGui::Dummy(ImVec2(12, 0));
        ImGui::SameLine();

        const int chosen=app.selected();
        if (chosen>=0 && size_t(chosen)<app.streams().size()) {
            const auto& c=app.streams()[chosen]->config;
            if (cwPeer(app,c)) {
                wide::controls(c);
                ImGui::SameLine();
            }
        }
        const GlobalRecorder::Status global = app.globalRecordingStatus();
        const bool globalBusy = app.globalRecordingActive();
        ImGui::BeginDisabled(!globalBusy && !app.globalRecordingAvailable());
        if (ImGui::Button(globalBusy ? i18n::tr("Stop global REC") : i18n::tr("Record all live"))) {
            app.toggleGlobalRecording();
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", i18n::tr("Records each live view to its own MKV in one session folder."));

        if (global.state == GlobalRecorder::State::Preparing) {
            ImGui::SameLine();
            ImGui::TextColored(theme::kPending, i18n::tr("Preparing %zu/%zu"), global.prepared,
                               global.participants);
        } else if (global.state == GlobalRecorder::State::Recording) {
            ImGui::SameLine();
            const int64_t seconds = global.durationMs / 1000;
            ImGui::TextColored(theme::kFailed, "REC %lld:%02lld  %s",
                               static_cast<long long>(seconds / 60),
                               static_cast<long long>(seconds % 60),
                               ui::humanBytes(global.bytes).c_str());
        } else if (global.state == GlobalRecorder::State::Error) {
            ImGui::SameLine();
            ImGui::TextColored(theme::kFailed, i18n::tr("Recording stopped"));
            ImGui::SetItemTooltip("%s", global.error.c_str());
        }

        if (!global.error.empty() && global.state != GlobalRecorder::State::Error) {
            ImGui::SameLine();
            ImGui::TextColored(theme::kFailed, "%s", i18n::tr("Some recordings failed"));
            ImGui::SetItemTooltip("%s", global.error.c_str());
        }
        ImGui::SameLine();
        if (ImGui::Button(i18n::tr("Reconnect all"))) {
            app.startStreams();
        }

        ImGui::SameLine();
        if (ImGui::Button(i18n::tr("Manage cameras"))) {
            app.setScreen(Screen::Cameras);
        }

        ImGui::SameLine();
        if (ImGui::Button(i18n::tr("Camera settings"))) {
            app.setScreen(Screen::Settings);
        }
        if (ImGui::Button(i18n::spanish ? "Biblioteca local" : "Local library")) requestRecordingLibrary();
        ImGui::SameLine();
        // Snapshot the displayed native frame; a panorama is two source lenses,
        // so offer each separately instead of exporting a misleading crop.
        CameraStream* selected = chosen >= 0 && size_t(chosen) < app.streams().size()
            ? app.streams()[size_t(chosen)].get() : nullptr;
        CameraStream* peer = selected && wide::supported(selected->config) && wide::settings(selected->config).enabled
            ? cwPeer(app, selected->config) : nullptr;
        if (peer) {
            CameraStream* first = selected->config.channel == "1" ? peer : selected;
            CameraStream* second = first == selected ? peer : selected;
            snapshotUi::draw(app, {{snapshotUi::liveTexture(first), first->config.label(), "PNG L1"},
                                   {snapshotUi::liveTexture(second), second->config.label(), "PNG L2"}}, true, selected == first ? 0 : 1);
        } else {
            snapshotUi::draw(app, {{snapshotUi::liveTexture(selected), selected ? selected->config.label() : "Camera"}}, true);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

} // namespace

void drawGridView(App& app) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 12));
    ImGui::BeginChild("##gridroot", ImVec2(0, 0), ImGuiChildFlags_None);


    // The toolbar has nowhere useful to go once the window itself has no menu
    // bar either, so fullscreen drops it too rather than leaving one lone bar
    // floating over the picture it was supposed to get out of the way of.
    if (!app.fullscreen()) {
        drawToolbar(app);
        ImGui::Dummy(ImVec2(0, 6));
    }

    auto& streams = app.streams();
    sampleGridRates(app);

    if (streams.empty()) {
        const ImVec2 available = ImGui::GetContentRegionAvail();
        ui::centeredNote(i18n::tr("No cameras yet. Use Manage cameras to add one."), available.x, available.y);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        return;
    }

    if (int selected = app.selected();
        selected < 0 || selected >= static_cast<int>(streams.size())) {
        app.setSelected(0);
    }

    int columns = 1;
    int rows = 1;
    gridDimensions(app.config().layout, streams.size(), columns, rows);

    std::vector<int> pairs(streams.size(),-1);
    for (int i=0;i<int(streams.size());++i) {
        auto& current=*streams[i];
        if (!wide::supported(current.config) || !current.config.enabled || !current.worker ||
            !wide::settings(current.config).enabled ||
            current.worker->status().state!=StreamState::Streaming) continue;
        auto* peer=cwPeer(app,current.config);
        if (!peer || peer->worker->status().state!=StreamState::Streaming) continue;
        for (int j=0;j<int(streams.size());++j)
            if (streams[j].get()==peer) { pairs[i]=j; break; }
    }
    const auto tiles=mosaic::pack(pairs,columns);
    if (app.config().layout==GridLayout::Auto) rows=tiles.back().row+1;
    const int visible=int(std::count_if(tiles.begin(),tiles.end(),[&](auto& t){return t.row<rows;}));
    if (!app.fullscreenTile() && std::none_of(tiles.begin(),tiles.begin()+visible,
        [&](auto& t){return t.contains(app.selected());})) app.setSelected(tiles.front().index);
    handleKeys(app,tiles,app.fullscreenTile()?int(tiles.size()):visible);
    const int selected=app.selected();
    if (app.fullscreen()) snapshotUi::fullscreenShortcut(app, streams[selected].get());
    const ImVec2 available=ImGui::GetContentRegionAvail();
    static double focusSince=-1;
    static int lastFocus=-1;
    if (app.fullscreenTile()) {
        if (lastFocus!=selected) { lastFocus=selected; focusSince=ImGui::GetTime(); }
        if (ImGui::GetTime()-focusSince>3.0) {
            // Release only presentation surfaces. Workers and recorders continue.
            for (int i=0;i<int(streams.size());++i)
                if (i!=selected && i!=pairs[selected] && streams[i]->texture.ready())
                    streams[i]->texture.reset();
        }
        drawTile(app,selected,*streams[selected],available,true);
        ImGui::EndChild();
        if (app.fullscreen()) snapshotUi::fullscreenNotice();
        ImGui::PopStyleVar();
        return;
    }
    lastFocus=-1;
    const auto gap=ImGui::GetStyle().ItemSpacing;
    const float w=std::max(1.f,(available.x-gap.x*(columns-1))/columns);
    const float h=std::max(1.f,(available.y-gap.y*(rows-1))/rows);
    const auto origin=ImGui::GetCursorPos();
    for (int i=0;i<visible;++i) {
        const auto& t=tiles[i];
        const int index=t.contains(selected)?selected:t.index;
        ImGui::SetCursorPos({origin.x+t.column*(w+gap.x),origin.y+t.row*(h+gap.y)});
        drawTile(app,index,*streams[index],{t.width*w+(t.width-1)*gap.x,h},
                 t.contains(selected),t.peer>=0);
    }
    if (visible<int(tiles.size())) {
        ImGui::TextColored(theme::kPending,i18n::tr("%zu more camera(s) do not fit this layout."),
                           tiles.size()-visible);
    }

    ImGui::EndChild();
    if (app.fullscreen()) snapshotUi::fullscreenNotice();
    ImGui::PopStyleVar();
}

} // namespace xv
