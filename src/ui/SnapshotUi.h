#pragma once
#include "app/App.h"
#include "app/Theme.h"
#include "render/Snapshot.h"
#include "ui/Locale.h"
#include <imgui.h>
#include <shellapi.h>
#include <future>
#include <initializer_list>
#include <span>

namespace xv::snapshotUi {
struct Target {
    const VideoFrameTexture* texture = nullptr;
    std::string name;
    const char* button = nullptr;
    CameraStream* refresh = nullptr; // global capture: update even a hidden live tile
};
struct State {
    std::future<snapshot::BatchResult> pending;
    snapshot::BatchResult last;
    size_t requested = 0;
    double finishedAt = -100.0;
};
inline State& shared() { static State state; return state; }
inline std::string utf8Name(const std::filesystem::path& file) {
    const auto text = file.filename().u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
inline void poll() {
    auto& state = shared();
    if (state.pending.valid() && state.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try { state.last = state.pending.get(); }
        catch (...) { state.last = {state.requested, 0, {}, "Capture could not be saved"}; }
        state.finishedAt = ImGui::GetTime();
    }
}
inline bool isLive(const CameraStream* s) {
    return s && s->config.enabled && !s->pausedForSd && s->worker && s->worker->running() &&
        s->worker->status().state == StreamState::Streaming;
}
inline const VideoFrameTexture* liveTexture(const CameraStream* s) {
    return isLive(s) && s->texture.ready() ? &s->texture : nullptr;
}
inline void capture(App& app, std::span<const Target> targets) {
    auto& state = shared();
    poll();
    if (targets.empty() || state.pending.valid()) return;
    state.requested = targets.size();
    state.last = {};
    auto stamp = snapshot::now();
    uint64_t used = 0;
    size_t skipped = 0;
    std::string firstError;
    std::vector<snapshot::NamedFrame> frames;
    const auto skip = [&](std::string error) {
        ++skipped;
        if (firstError.empty()) firstError = std::move(error);
    };
    try {
        for (const auto& target : targets) {
            VideoFrameTexture temporary; // only allocates if a hidden lens has no presentation surface
            const VideoFrameTexture* texture = target.texture;
            if (target.refresh) {
                if (!isLive(target.refresh)) { skip("Stream is no longer live"); continue; }
                // A focused tile or small layout may not be presenting this camera.
                // Pull its newest pending decoded frame on demand, without a new connection.
                auto& surface = target.refresh->texture.ready() ? target.refresh->texture : temporary;
                target.refresh->worker->present(app.gpu(), surface);
                texture = isLive(target.refresh) && surface.ready() ? &surface : nullptr;
            }
            if (!texture || !texture->ready()) { skip("No decoded frame"); continue; }
            const auto bytes = uint64_t(texture->width()) * texture->height() * 4;
            if (!snapshot::fitsBatch(used, bytes)) { skip("Capture memory limit"); continue; }
            snapshot::Frame frame;
            std::string error;
            bool copied;
            {
                D3D11Context::ContextLock lock(app.gpu());
                copied = snapshot::readback(app.gpu().device(), app.gpu().context(), texture->view(), frame, error);
            }
            if (!copied) { skip(std::move(error)); continue; }
            used += frame.bgra.size();
            frames.push_back({std::move(frame), target.name});
        }
        if (frames.empty()) {
            state.last = {state.requested, 0, {}, firstError.empty() ? "No decoded frame" : firstError};
            state.finishedAt = ImGui::GetTime();
            return;
        }
        const auto directory = app.config().recordingsDirectory() / L"Snapshots";
        state.pending = std::async(std::launch::async,
            [directory, stamp, frames = std::move(frames), skipped, firstError = std::move(firstError)]() mutable {
                return snapshot::saveBatch(directory, stamp, std::move(frames), skipped, std::move(firstError));
            });
    } catch (...) {
        state.last = {state.requested, 0, {}, "Capture could not be started"};
        state.finishedAt = ImGui::GetTime();
    }
}
inline void captureAllLive(App& app) {
    std::vector<Target> targets;
    for (auto& s : app.streams()) {
        if (isLive(s.get())) targets.push_back({nullptr, s->config.label(), nullptr, s.get()});
    }
    capture(app, targets);
}
inline bool shortcut() {
    const auto& io = ImGui::GetIO();
    return !io.WantTextInput && !io.KeyCtrl && !io.KeyAlt && !io.KeyShift && !io.KeySuper &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        ImGui::IsKeyPressed(ImGuiKey_F12, false);
}
inline void drawStatus() {
    const auto& state = shared();
    const bool es = i18n::spanish;
    if (state.pending.valid()) {
        ImGui::TextColored(theme::kPending, "%s", es ? "Guardando PNG..." : "Saving PNG...");
    } else if (state.last.requested) {
        const auto& result = state.last;
        if (result.saved == result.requested) {
            ImGui::TextColored(theme::kAccent, es ? "PNG guardados: %zu/%zu" : "PNG saved: %zu/%zu",
                result.saved, result.requested);
        } else {
            ImGui::TextColored(result.saved ? theme::kPending : theme::kFailed,
                es ? "PNG guardados: %zu/%zu" : "PNG saved: %zu/%zu", result.saved, result.requested);
        }
        if (!result.firstError.empty()) ImGui::SetItemTooltip("%s", result.firstError.c_str());
        else if (!result.lastPath.empty()) ImGui::SetItemTooltip("%s", utf8Name(result.lastPath).c_str());
    }
}
inline void draw(App& app, std::initializer_list<Target> targets, bool allLive = false, size_t shortcutIndex = 0) {
    poll();
    auto& state = shared();
    const bool es = i18n::spanish;
    const auto directory = app.config().recordingsDirectory() / L"Snapshots";
    const bool pressed = shortcut();
    size_t index = 0;
    for (const auto& target : targets) {
        if (index != 0) ImGui::SameLine();
        ImGui::PushID(static_cast<int>(index));
        const bool available = target.texture && target.texture->ready() && !state.pending.valid();
        ImGui::BeginDisabled(!available);
        const bool clicked = ImGui::Button(target.button ? target.button : es ? "Captura PNG" : "Capture PNG");
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", es ? "Imagen original sin zoom ni interfaz (F12: lente seleccionada)."
                                      : "Source image without zoom or UI (F12: selected lens).");
        if (available && (clicked || (pressed && index == shortcutIndex))) {
            capture(app, std::span<const Target>(&target, 1));
        }
        ++index;
        ImGui::PopID();
    }
    if (allLive) {
        bool any = false;
        for (auto& s : app.streams()) if (isLive(s.get())) { any = true; break; }
        ImGui::SameLine();
        ImGui::BeginDisabled(!any || state.pending.valid());
        const bool clicked = ImGui::Button(es ? "Capturar todas" : "Capture all live");
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", es ? "Una imagen por lente activa (LAN/CS2), incluso fuera de la vista. No incluye HLS."
            : "One PNG per live lens (LAN/CS2), even outside the layout. HLS not included.");
        if (clicked && any && !state.pending.valid()) captureAllLive(app);
    }
    if (index) ImGui::SameLine();
    if (ImGui::Button(es ? "Abrir capturas" : "Open snapshots")) {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec || reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
            state.last = {1, 0, {}, "Cannot open capture folder"};
            state.finishedAt = ImGui::GetTime();
        }
    }
    if (state.pending.valid() || state.last.requested) { ImGui::SameLine(); drawStatus(); }
}
inline void fullscreenShortcut(App& app, CameraStream* selected) {
    poll();
    if (!shortcut() || shared().pending.valid() || !liveTexture(selected)) return;
    const Target target{liveTexture(selected), selected->config.label()};
    capture(app, std::span<const Target>(&target, 1));
}
inline void fullscreenNotice() {
    poll();
    auto& state = shared();
    if (!state.pending.valid() && ImGui::GetTime() - state.finishedAt > 3.0) return;
    const auto* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 16.f, vp->WorkPos.y + 16.f),
        ImGuiCond_Always, ImVec2(1.f, 0.f));
    ImGui::SetNextWindowBgAlpha(.9f);
    constexpr auto flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##snapshot-notice", nullptr, flags)) drawStatus();
    ImGui::End();
}
}

