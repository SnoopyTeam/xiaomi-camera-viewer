#include "ui/Views.h"
#include "media/RecordingPolicy.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string>

#include "app/App.h"
#include "app/Theme.h"
#include "cloud/Miot.h"
#include "ui/Locale.h"

namespace xv {
namespace {

// Which tile currently has a direction held down. Only the focused tile draws
// the pad, so a single slot is enough and it makes releasing outside the button
// still send a stop.
struct HeldMove {
    const CameraStream* stream = nullptr;
    std::string direction;
};

HeldMove& held() {
    static HeldMove state;
    return state;
}

// The settings worth reaching without leaving the picture. Everything else
// stays in the settings panel, where there is room to explain it.
constexpr const char* kAlarmKey = "hl-audible-alarm";
// Not the status indicator on the case: the button says LED but switches the
// fill light, which is the one that changes the picture.
constexpr const char* kLightKey = "hl-filllight-switch";
constexpr const char* kNightKey = "night-shot";

constexpr const char* kAlarmLabel = "Alarm";
constexpr const char* kLightLabel = "LED";
constexpr const char* kRecordLabel = "Record";
constexpr const char* kStopLabel = "Stop";
constexpr const char* kListenLabel = "Listen";
constexpr const char* kMuteLabel = "Mute";

// Draws an arrow button that reports being held rather than clicked. The camera
// moves one step per command, so the worker repeats it for as long as this stays
// held down.
bool holdButton(const char* label, ImVec2 size) {
    ImGui::Button(i18n::tr(label), size);
    return ImGui::IsItemActive();
}

// One setting the pad offers, paired with what the camera last said about it.
struct Quick {
    const MiotProperty* property = nullptr;
    std::optional<MiotValue> value;
    bool shown = false;

    [[nodiscard]] bool on() const { return value.has_value() && value->asBool(); }
    [[nodiscard]] int current() const { return value.has_value() ? value->asInt() : -1; }
};

struct Controls {
    Quick alarm;
    Quick light;
    Quick night;
    bool unavailable = false; // the camera's settings could not be read at all
    bool locked = false;      // read in progress, or a write still going out

    // Not a camera setting: recording happens here, on this machine. It shares
    // the pad because it belongs to the same question as the rest of it -- what
    // to do about what is on screen right now.
    bool arrows = false;   // this lens can be pointed
    bool recording = false;
    bool recordingLive = false; // a file is actually open, not just requested
    std::string recordingLabel;
    std::string recordingError;
    std::string recordingFile;

    // Listening, which is the same kind of thing: local, immediate, and about
    // the camera on screen rather than a setting the camera keeps.
    bool listening = false;
    std::string audioFormat; // what the camera sends, empty until it sends any
    std::string audioError;  // why there is no sound, about the PC's speakers
};

Quick quickControl(const CameraStream& stream, const char* key) {
    Quick quick;
    quick.property = findCameraProperty(stream.config.model, key);
    if (quick.property == nullptr) {
        return quick;
    }
    if (stream.miot) {
        quick.value = stream.miot->find(quick.property->siid, quick.property->piid);
    }
    // Dropped only once the camera has actually turned it down. Until the first
    // read lands everything is drawn, disabled, so the pad does not change size
    // the moment the answer arrives.
    quick.shown = !stream.miotLoaded || (quick.value.has_value() && quick.value->present);
    return quick;
}

Controls readControls(const App& app, const CameraStream& stream) {
    Controls controls;
    controls.arrows = stream.config.motorised();

    if (stream.worker) {
        const StreamWorker::Status status = stream.worker->status();
        controls.recording = stream.worker->recordingRequested();
        controls.recordingLive = status.recording;

        controls.listening = status.audible;
        controls.audioFormat = status.audio;
        if (controls.listening) {
            controls.audioError = app.audioError();
        }

        controls.recordingError = status.recordingError;
        controls.recordingFile = status.recordingPath;

        if (status.recording) {
            const auto seconds = status.recordedMs / 1000;
            const double megabytes = static_cast<double>(status.recordedBytes) / (1024.0 * 1024.0);
            controls.recordingLabel =
                std::format("{}:{:02} - {:.0f} MB", seconds / 60, seconds % 60, megabytes);
        } else if (controls.recording) {
            // Kept short because it has to fit beside the button. What it is
            // waiting for is a keyframe, which the tooltip says.
            controls.recordingLabel = i18n::tr("starting");
        }
    }

    controls.unavailable = !stream.miotError.empty();
    controls.locked = stream.miotTask.busy() || !stream.miotLoaded;
    if (controls.unavailable) {
        return controls;
    }

    controls.alarm = quickControl(stream, kAlarmKey);
    controls.light = quickControl(stream, kLightKey);
    controls.night = quickControl(stream, kNightKey);
    return controls;
}

// How big everything in the pad is.
//
// Measured rather than hardcoded, so the box cannot end up smaller than the
// contents it has to hold, and so it still fits when the UI scale grows the font
// and the frame padding along with it, or when a camera offers only some of the
// controls.
struct PadMetrics {
    ImVec2 padding{10.0f, 8.0f};
    ImVec2 spacing{4.0f, 4.0f};
    ImVec2 arrow;
    ImVec2 toggle;
    ImVec2 segment;
    ImVec2 record;
    ImVec2 listen;
    ImVec2 size;
};

float buttonWidthFor(const char* label) {
    return ImGui::CalcTextSize(i18n::tr(label)).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

float nightButtonWidthFor(const char* label) {
    return ImGui::CalcTextSize(i18n::tr(label)).x + ImGui::GetStyle().FramePadding.x * 1.5f;
}

PadMetrics measurePad(const Controls& controls) {
    PadMetrics m;

    const float arrow = std::round(ImGui::GetFontSize() * 2.4f);
    m.arrow = ImVec2(arrow, arrow);

    const float frame = ImGui::GetFrameHeight();
    const float text = ImGui::GetTextLineHeight();

    const bool toggles = controls.alarm.shown || controls.light.shown;
    const auto segments =
        controls.night.shown ? controls.night.property->options.size() : size_t{0};

    // The two buttons keep their widths whichever labels they show. The recording
    // status below them is measured from a specimen so the pad does not move as
    // its elapsed time and file size change.
    m.record = ImVec2(std::max(buttonWidthFor(kRecordLabel), buttonWidthFor(kStopLabel)), frame);
    m.listen = ImVec2(std::max(buttonWidthFor(kListenLabel), buttonWidthFor(kMuteLabel)), frame);

    // Wide enough for the widest row, so nothing has to be cut short.
    float width = m.record.x + 2*m.spacing.x + m.listen.x + buttonWidthFor("Mantener para hablar");
    if (!controls.recordingLabel.empty()) {
        const float dotAndGap = text * 0.52f + 6.0f;
        width = std::max(width, dotAndGap + ImGui::CalcTextSize("000:00 - 0000 MB").x);
    }
    if (controls.arrows) {
        width = std::max(width, arrow * 3.0f + m.spacing.x * 2.0f);
    }
    if (toggles) {
        width = std::max(width, (std::max(buttonWidthFor(kAlarmLabel),
                                          buttonWidthFor(kLightLabel))) *
                                        2.0f +
                                    m.spacing.x);
    }
    if (segments > 0) {
        float segment = 0.0f;
        for (const MiotEnumOption& option : controls.night.property->options) {
            segment = std::max(segment, nightButtonWidthFor(option.label));
        }
        width = std::max(width, segment * static_cast<float>(segments) +
                                   m.spacing.x * static_cast<float>(segments - 1));
    }

    // Stacked down the pad, with one spacing between each neighbouring pair.
    float content = 0.0f;
    int rows = 0;
    if (controls.arrows) {
        content += arrow * 3.0f;
        rows += 3;
    }
    if (controls.unavailable) {
        content += text;
        rows += 1;
    }
    if (toggles) {
        content += frame;
        rows += 1;
    }
    if (segments > 0) {
        content += text + frame; // the "Night vision" label and its buttons
        rows += 2;
    }
    content += frame; // the record and listen buttons, which every camera has
    rows += 1;
    if (!controls.recordingLabel.empty()) {
        content += text + 2.0f;
        rows += 1;
    }
    content += m.spacing.y * static_cast<float>(std::max(rows - 1, 0));

    m.toggle = ImVec2((width - m.spacing.x) * 0.5f, frame);
    if (segments > 0) {
        m.segment = ImVec2(
            (width - m.spacing.x * static_cast<float>(segments - 1)) / static_cast<float>(segments),
            frame);
    }
    m.size = ImVec2(width + m.padding.x * 2.0f, content + m.padding.y * 2.0f);
    return m;
}

// A button that stays lit while the setting is on, so the state is readable at
// a glance without a label spelling it out.
bool litButton(const char* label, bool lit, ImVec2 size, ImVec4 tint) {
    if (lit) {
        ImGui::PushStyleColor(ImGuiCol_Button, tint);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                              ImVec4(tint.x * 1.15f, tint.y * 1.15f, tint.z * 1.15f, tint.w));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, tint);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.06f, 0.06f, 0.08f, 1.0f));
    }
    const bool pressed = ImGui::Button(i18n::tr(label), size);
    if (lit) {
        ImGui::PopStyleColor(4);
    }
    return pressed;
}

void drawQuickControls(App& app, CameraStream& stream, const PadMetrics& pad,
                       const Controls& controls) {
    if (controls.unavailable) {
        ImGui::TextColored(theme::kFailed, i18n::tr("Controls unavailable"));
        ImGui::SetItemTooltip("%s", stream.miotError.c_str());
        return;
    }

    ImGui::BeginDisabled(controls.locked);

    const bool both = controls.alarm.shown && controls.light.shown;
    const ImVec2 toggleSize = both ? pad.toggle : ImVec2(-1.0f, pad.toggle.y);

    if (controls.alarm.shown) {
        // Red, because this one is a siren and setting it off by accident is
        // worth making obvious.
        if (litButton(kAlarmLabel, controls.alarm.on(), toggleSize, theme::kFailed)) {
            app.writeSetting(stream, *controls.alarm.property, Json(!controls.alarm.on()));
        }
        ImGui::SetItemTooltip(i18n::tr("The camera's audible alarm"));
    }

    if (controls.light.shown) {
        if (both) {
            ImGui::SameLine();
        }
        if (litButton(kLightLabel, controls.light.on(), toggleSize, theme::kAccent)) {
            app.writeSetting(stream, *controls.light.property, Json(!controls.light.on()));
        }
        ImGui::SetItemTooltip(i18n::tr("The camera's fill light"));
    }

    if (controls.night.shown) {
        ImGui::TextColored(theme::kMuted, i18n::tr("Night vision"));

        const auto& options = controls.night.property->options;
        for (size_t i = 0; i < options.size(); ++i) {
            if (i > 0) {
                ImGui::SameLine();
            }
            const bool active = options[i].value == controls.night.current();
            if (litButton(options[i].label, active, pad.segment, theme::kAccent) && !active) {
                app.writeSetting(stream, *controls.night.property, Json(options[i].value));
            }
        }
    }

    ImGui::EndDisabled();
}

void drawListenControl(App& app, CameraStream& stream, const PadMetrics& pad,
                       const Controls& controls) {
    // A camera that is not sending audio has nothing to listen to, and a button
    // that would silently do nothing is worse than one that says why.
    const bool silent = controls.audioFormat.empty();

    ImGui::BeginDisabled(silent);
    if (litButton(controls.listening ? kMuteLabel : kListenLabel, controls.listening, pad.listen,
                  theme::kAccent)) {
        app.toggleListening(stream);
    }
    ImGui::EndDisabled();

    if (silent) {
        ImGui::SetItemTooltip(i18n::tr("This camera is not sending any audio"));
    } else if (!controls.audioError.empty()) {
        ImGui::SetItemTooltip(i18n::tr("No sound: %s"), controls.audioError.c_str());
    } else if (controls.listening) {
        ImGui::SetItemTooltip(i18n::tr("Listening to %s. Use the Windows volume mixer to set the level."),
                              controls.audioFormat.c_str());
    } else {
        ImGui::SetItemTooltip(i18n::tr("Hear this camera (%s). Only one camera plays at a time."),
                              controls.audioFormat.c_str());
    }
}

void drawRecordControl(App& app, CameraStream& stream, const PadMetrics& pad,
                       const Controls& controls) {
    const float rowStart = ImGui::GetCursorPosX();
    const float rowWidth = ImGui::GetContentRegionAvail().x;

    if (litButton(controls.recording ? kStopLabel : kRecordLabel, controls.recording, pad.record,
                  theme::kFailed)) {
        app.toggleRecording(stream);
    }

    if (!controls.recordingError.empty()) {
        ImGui::SetItemTooltip(i18n::tr("Recording stopped: %s"), controls.recordingError.c_str());
    } else if (controls.recordingLive) {
        ImGui::SetItemTooltip(i18n::tr("Writing %s"), controls.recordingFile.c_str());
    } else if (controls.recording) {
        ImGui::SetItemTooltip(i18n::tr("Waiting for a keyframe, which is where the file has to start"));
    } else {
        ImGui::SetItemTooltip(i18n::tr("Save this stream to a Matroska file, exactly as the camera "
                              "sends it, with its audio"));
    }

    if (stream.worker) {
        ImGui::SameLine();
        const int state=stream.worker->talkState();
        const bool es=i18n::spanish;
        const char* label=state==2 ? (es?"Enviando voz":"Sending voice") :
            state==1 ? (es?"Conectando...":"Starting...") :
            state<0 ? (es?"Error de voz":"Voice error") :
            (es?"Mantén para hablar":"Hold to talk");
        ImGui::BeginDisabled(controls.listening || controls.audioFormat.empty());
        if (state==2) ImGui::PushStyleColor(ImGuiCol_ButtonActive,ImVec4(.85f,.12f,.1f,1));
        ImGui::Button(std::format("{}###talk",label).c_str(),ImVec2(buttonWidthFor("Mantener para hablar"),pad.listen.y));
        if (state==2) ImGui::PopStyleColor();
        const bool held=ImGui::IsItemActive() && ImGui::IsItemHovered() && ImGui::IsMouseDown(0)
            && !controls.listening && !controls.audioFormat.empty();
        stream.worker->talkButton(held && ImGui::IsItemClicked(0),held);
        ImGui::EndDisabled();
        if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            const char* hint=controls.listening ? (es?"Silencia la escucha primero":"Mute listening first") :
                controls.audioFormat.empty() ? (es?"Sin formato de audio":"No audio format") :
                state==-1 ? (es?"Comprueba el micrófono y sus permisos":"Check microphone permissions and device") :
                state==-2 ? (es?"Formato incompatible":"Unsupported audio format") :
                state==-3 ? (es?"Fallo de conexión con la cámara":"Camera connection failed") :
                (es?"Experimental. Mantén pulsado para enviar voz. Máximo 30 s.":"Experimental. Hold to send voice for up to 30 s.");
            ImGui::SetTooltip("%s",hint);
        }
    }
    ImGui::SameLine(rowStart + rowWidth - pad.listen.x);
    drawListenControl(app, stream, pad, controls);

    if (controls.recordingLabel.empty()) {
        return;
    }

    ImGui::AlignTextToFramePadding();

    if (!controls.recordingLive) {
        ImGui::TextColored(theme::kPending, "%s", i18n::tr(controls.recordingLabel.c_str()));
        return;
    }

    // The dot is what makes a recording pad recognisable at a glance; the rest is
    // for deciding whether to stop.
    const float line = ImGui::GetTextLineHeight();
    const float radius = line * 0.26f;
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(cursor.x + radius, cursor.y + line * 0.5f),
                                                radius, ImGui::GetColorU32(theme::kFailed));
    ImGui::Dummy(ImVec2(radius * 2.0f, line));
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::TextColored(theme::kMuted, "%s", controls.recordingLabel.c_str());
}

} // namespace

void drawPtzOverlay(App& app, CameraStream& stream, float x, float y, float width, float height) {
    // Remote controls are in their own child window so the tile's
    // full-picture focus button cannot consume a click on the pad.
    if (stream.worker && stream.worker->status().protocol == "cs2-relay") {
        const auto status = stream.worker->status();
        const bool motor = supportsRemotePtz(stream.config);
        const bool audio = stream.config.remoteAudio;
        const bool talk = supportsRemoteTalk(stream.config);
        const bool rec=app.recording(stream);
        const bool live = status.state == StreamState::Streaming;
        const bool listening = app.listening(stream);
        const bool ready = live && !status.audio.empty();
        const float h = ImGui::GetFrameHeight();
        const float pad = 8.0f;
        const float gap = 4.0f;
        const float step = std::max(h, ImGui::CalcTextSize(">").x + 16.f);
        const float listenWidth = std::max(buttonWidthFor(kListenLabel), buttonWidthFor(kMuteLabel)) + 8.0f;
        const float caption = motor ? ImGui::CalcTextSize("PTZ (exp.)").x : 0.0f;
        const float talkWidth = ImGui::CalcTextSize(i18n::spanish ?
            "Mantener para hablar" : "Hold to talk (exp.)").x + 24.f;
        const float controlsWidth = (motor ? std::max(4*step+3*gap, caption) : 0.f) +
            (audio ? listenWidth + (motor ? gap : 0.f) : 0.f);
        const bool firstRow=motor || audio;
        const float recordWidth=std::max(buttonWidthFor("Stop recording"),buttonWidthFor("Detener grabacion"))+8.f;
        const float cw=2*pad+std::max({controlsWidth,talk?talkWidth:0.f,recordWidth});
        const float ch=h+2*pad+(firstRow?h+gap:0.f)+(motor?ImGui::GetTextLineHeight()+gap:0.f)
            +(talk?h+gap:0.f);
        if (width < cw + 28.0f || height < ch + 28.0f) return;
        ImGui::PushID(&stream);
        ImGui::SetCursorScreenPos(ImVec2(x + 14.0f, y + height - ch - 14.0f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(.05f,.05f,.07f,.80f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad,pad));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap,gap));
        if (ImGui::BeginChild("##cs2controls", ImVec2(cw, ch),
                ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            if (motor) {
                ImGui::TextDisabled("PTZ (exp.)");
                ImGui::BeginDisabled(!live);
                constexpr const char* labels[] = {"<", "^", "v", ">"};
                constexpr const char* dirs[] = {"left", "up", "down", "right"};
                for (int i=0; i<4; ++i) {
                    if (i) ImGui::SameLine();
                    if (ImGui::Button(labels[i], ImVec2(step,h)))
                        stream.worker->requestRemotePtzStep(dirs[i]);
                    ImGui::SetItemTooltip("%s", i18n::spanish ?
                        "Un paso remoto; confirma el movimiento en el video." :
                        "One remote step; confirm movement in the video.");
                }
                ImGui::EndDisabled();
                if (audio) ImGui::SameLine();
            }
            if (audio) {
                ImGui::BeginDisabled(!listening && (!ready || stream.worker->talkState() > 0));
                if (litButton(listening ? kMuteLabel : kListenLabel, listening,
                        ImVec2(listenWidth,h), theme::kAccent)) app.toggleListening(stream);
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("%s", ready ? status.audio.c_str() :
                    (i18n::spanish ? "Esperando audio CS2" : "Waiting for CS2 audio"));
            }
            const bool canRecord=xv::recording::canStartRemoteRecording(live,audio,!status.audio.empty());
            ImGui::BeginDisabled(!rec && !canRecord);
            const char* recordLabel=rec?(i18n::spanish?"Detener grabacion":"Stop recording"):
                (i18n::spanish?"Grabar":"Record");
            if(litButton(recordLabel,rec,ImVec2(-1.f,h),theme::kFailed)) app.toggleRecording(stream);
            ImGui::EndDisabled();
            if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                if(!status.recordingError.empty()) ImGui::SetTooltip("%s",status.recordingError.c_str());
                else if(status.recording) ImGui::SetTooltip("%s",status.recordingPath.c_str());
                else if(rec) ImGui::SetTooltip("%s",i18n::spanish?"Esperando fotograma clave":"Waiting for a keyframe");
                else if(!live) ImGui::SetTooltip("%s",i18n::spanish?"Sin video en directo":"No live video");
                else if(audio && !ready) ImGui::SetTooltip("%s",i18n::spanish?"Esperando formato de audio remoto":"Waiting for remote audio format");
                else ImGui::SetTooltip("%s",audio?(i18n::spanish?"MKV con video CS2 y audio de la camara":"MKV with CS2 video and camera audio"):
                    (i18n::spanish?"MKV solo video; audio remoto desactivado":"Video-only MKV; online audio is off"));
            }
            if (talk) {
                const int state = stream.worker->talkState();
                const bool es = i18n::spanish;
                const char* label = state == 2 ? (es ? "Enviando voz..." : "Sending voice...") :
                    state == 1 ? (es ? "Conectando..." : "Starting...") :
                    state < 0 ? (es ? "Error de voz" : "Voice error") :
                    (es ? "Mantener para hablar" : "Hold to talk (exp.)");
                ImGui::BeginDisabled(!ready || listening);
                if (state == 2) ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(.85f,.12f,.1f,1));
                ImGui::Button(std::format("{}###remotetalk", label).c_str(), ImVec2(-1.f,h));
                if (state == 2) ImGui::PopStyleColor();
                const bool held = ready && !listening && ImGui::IsItemActive() &&
                                  ImGui::IsItemHovered() && ImGui::IsMouseDown(0);
                const bool pressed = held && ImGui::IsItemClicked(0);
                if (pressed) app.muteAll();
                stream.worker->talkButton(pressed, held);
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    const char* hint = listening ? (es ? "Silencia la escucha primero" : "Mute listening first") :
                        state == -1 ? (es ? "Comprueba el microfono y permisos" : "Check microphone and permissions") :
                        state == -2 ? (es ? "Formato incompatible" : "Unsupported audio format") :
                        state == -3 ? (es ? "Fallo de la conexion de voz" : "Voice connection failed") :
                        (es ? "Envia voz solo mientras mantengas pulsado. Maximo 30 s." :
                              "Sends voice only while held. Maximum 30 s.");
                    ImGui::SetTooltip("%s", hint);
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::PopID();
        return;
    }

    // The pad shows live camera state, so looking at it is what triggers the
    // first read. Same on-demand rule the settings panel follows, for the same
    // reason: every refresh is a round trip to Xiaomi's cloud.
    if (!stream.miotLoaded && !stream.miotTask.busy() && stream.miotError.empty()) {
        app.loadSettingsFor(stream);
    }

    const Controls controls = readControls(app, stream);
    const PadMetrics pad = measurePad(controls);

    // On a small tile the pad would cover the picture it is meant to aim, so it
    // is simply not drawn.
    if (width < pad.size.x + 40.0f || height < pad.size.y + 40.0f) {
        return;
    }

    ImGui::PushID(&stream);

    // The pad gives way to the picture when nobody is using it: after a few
    // idle seconds it shrinks to one small button in the same corner, and any
    // movement over the picture brings it back. A held arrow keeps it open,
    // since the camera is turning on its behalf.
    struct PadIdle {
        const void* stream = nullptr;
        double lastActive = 0.0;
    };
    static PadIdle idle;
    constexpr double kIdleSeconds = 4.0;

    const double now = ImGui::GetTime();
    if (idle.stream != &stream) {
        idle.stream = &stream;
        idle.lastActive = now;
    }
    {
        const ImGuiIO& io = ImGui::GetIO();
        const bool overPicture =
            ImGui::IsMouseHoveringRect(ImVec2(x, y), ImVec2(x + width, y + height), false);
        const bool pointerActive =
            overPicture && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f ||
                            ImGui::IsAnyMouseDown() || io.MouseWheel != 0.0f);
        const bool arrowKeys =
            ImGui::IsKeyDown(ImGuiKey_LeftArrow) || ImGui::IsKeyDown(ImGuiKey_RightArrow) ||
            ImGui::IsKeyDown(ImGuiKey_UpArrow) || ImGui::IsKeyDown(ImGuiKey_DownArrow);
        const bool turning = held().stream == &stream && !held().direction.empty();
        if (pointerActive || arrowKeys || turning) {
            idle.lastActive = now;
        }
    }

    if (now - idle.lastActive > kIdleSeconds) {
        // Inside the PushID above, so leaving early has to pop it too.
        const char* label = controls.recording ? i18n::tr("Recording now") : i18n::tr("Show controls");
        const ImVec2 size(ImGui::CalcTextSize(label).x + 24.0f, ImGui::GetFrameHeight());
        ImGui::SetCursorScreenPos(ImVec2(x + 14.0f, y + height - size.y - 14.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.05f, 0.05f, 0.07f, 0.55f));
        if (controls.recording) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kFailed);
        }
        if (ImGui::Button(label, size)) {
            idle.lastActive = now;
        }
        if (controls.recording) {
            ImGui::PopStyleColor();
        }
        ImGui::PopStyleColor();
        ImGui::SetItemTooltip("%s", i18n::tr("Move the mouse over the picture to show the controls."));
        ImGui::PopID();
        return;
    }

    const ImVec2 origin(x + 14.0f, y + height - pad.size.y - 14.0f);
    ImGui::SetCursorScreenPos(origin);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.05f, 0.05f, 0.07f, 0.72f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad.padding);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, pad.spacing);

    if (ImGui::BeginChild("##ptz", pad.size,
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        if (controls.arrows) {
            const ImVec2 buttonSize = pad.arrow;

            std::string direction;

            // Up
            ImGui::Dummy(ImVec2(pad.arrow.x, 0));
            ImGui::SameLine();
            if (holdButton("^##up", buttonSize)) {
                direction = "up";
            }

            // Left, centre, right
            if (holdButton("<##left", buttonSize)) {
                direction = "left";
            }
            ImGui::SameLine();
            ImGui::Dummy(buttonSize);
            ImGui::SameLine();
            if (holdButton(">##right", buttonSize)) {
                direction = "right";
            }

            // Down
            ImGui::Dummy(ImVec2(pad.arrow.x, 0));
            ImGui::SameLine();
            if (holdButton("v##down", buttonSize)) {
                direction = "down";
            }

            // The hold is renewed every frame rather than only on the first one.
            // The worker keeps stepping while it is renewed and gives up shortly
            // after the renewals stop, so a pad that disappears mid-press -- the
            // stream drops, the tile loses focus -- cannot leave the camera
            // turning.
            HeldMove& state = held();
            const bool isThisTile = state.stream == &stream;

            if (!direction.empty()) {
                state.stream = &stream;
                state.direction = direction;
                if (stream.worker) {
                    stream.worker->holdPtz(direction);
                }
            } else if (isThisTile && !state.direction.empty()) {
                state.direction.clear();
                state.stream = nullptr;
                if (stream.worker) {
                    stream.worker->releasePtz();
                }
            }
        }

        drawQuickControls(app, stream, pad, controls);
        drawRecordControl(app, stream, pad, controls);
    }
    ImGui::EndChild();

    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::PopID();
}

} // namespace xv
