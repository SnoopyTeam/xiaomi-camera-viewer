#include "ui/Views.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <format>
#include <map>
#include <string>
#include <system_error>

#include "app/App.h"
#include "app/Theme.h"
#include "ui/Locale.h"
#include "ui/CloudPreview.h"
#include "ui/RelayCheck.h"

namespace xv {
namespace {
// Session-only tools, deliberately separate from ordinary camera management.
bool cameraTestsMode=false;

// The cloud reports 0.0.0.0 for a camera it has no address for, which is not an
// address anyone can dial. The bridge finds those by MAC instead, so this only
// decides what to show, not whether the camera can be used.
bool hasAddress(const std::string& ip) {
    return !ip.empty() && ip != "0.0.0.0";
}

// Returns by value: a numeric profile has no static label to point at, and
// returning c_str() of a local would dangle.
std::string qualityLabel(const std::string& quality) {
    if (quality == "sd") return i18n::tr("Standard");
    if (quality == "auto") return i18n::tr("Automatic");
    if (quality.empty() || quality == "hd") return i18n::tr("High");
    return i18n::tr("Profile ") + quality;
}

// What "High" resolves to depends on the model, and the table cannot cover
// every camera, so the numeric profiles are offered as a manual override.
constexpr std::array<const char*, 3> kNamedQualities{"hd", "sd", "auto"};
constexpr std::array<const char*, 6> kNumberedQualities{"0", "1", "2", "3", "4", "5"};
constexpr auto kQualityProfileTestDuration = std::chrono::seconds(30);

using QualityProfileTestResult = CameraStream::QualityProfileTestResult;
using QualityProfileTest = CameraStream::QualityProfileTest;

std::string resolutionSummary(const QualityProfileTestResult& result) {
    std::string summary;
    for (const std::string& resolution : result.resolutions) {
        if (!summary.empty()) {
            summary += " -> ";
        }
        summary += resolution;
    }
    return summary;
}

void beginQualityProfileTest(App& app, CameraStream& stream, size_t profile,
                             bool rawCapture = false) {
    QualityProfileTest& test = stream.qualityProfileTest;
    if (profile >= test.results.size() || test.activeProfile >= 0 ||
        test.rawCaptureAnalysisTask.busy()) {
        return;
    }

    QualityProfileTestResult& result = test.results[profile];
    result = {};
    result.state = QualityProfileTestResult::State::Testing;
    result.rawCapture = rawCapture;
    test.activeProfile = static_cast<int>(profile);
    test.started = true;
    test.rawCapture = rawCapture;
    test.rawCaptureStopRequested = false;
    test.error.clear();
    test.copied = false;

    stream.config.quality = kNumberedQualities[profile];
    if (rawCapture) {
        if (!app.startRawVideoCapture(stream, kNumberedQualities[profile])) {
            result.state = QualityProfileTestResult::State::Complete;
            result.rawCaptureState = StreamWorker::RawCaptureState::Failed;
            result.message = "Could not start the raw capture.";
            test.error = result.message;
            test.activeProfile = -1;
            test.rawCapture = false;
            return;
        }
    } else {
        app.restartStream(stream);
    }
    test.deadline = std::chrono::steady_clock::now() + kQualityProfileTestDuration;
}

void updateQualityProfileTest(App& app, CameraStream& stream) {
    QualityProfileTest& test = stream.qualityProfileTest;
    if (auto analysis = test.rawCaptureAnalysisTask.poll()) {
        const int profile = test.rawCaptureAnalysisProfile;
        if (profile >= 0 && static_cast<size_t>(profile) < test.results.size()) {
            test.results[static_cast<size_t>(profile)].rawCaptureAnalysis = *analysis;
        }
        test.rawCaptureAnalysisProfile = -1;
    }

    if (test.activeProfile < 0 || !stream.worker) {
        return;
    }

    const StreamWorker::Status status = stream.worker->status();
    QualityProfileTestResult& result =
        test.results[static_cast<size_t>(test.activeProfile)];
    if (!status.codec.empty()) {
        result.codec = status.codec;
    }
    if (!status.rawCaptureCodec.empty()) {
        result.codec = status.rawCaptureCodec;
    }
    if (!status.protocol.empty()) {
        result.protocol = status.protocol;
    }
    if (!status.rawCaptureFile.empty()) {
        result.rawCaptureFile = status.rawCaptureFile;
    }
    if (status.framesDecoded > 0 && status.width > 0 && status.height > 0) {
        const std::string resolution = std::format("{}x{}", status.width, status.height);
        if (result.resolutions.empty() || result.resolutions.back() != resolution) {
            result.resolutions.push_back(resolution);
        }
    }

    if (test.rawCapture) {
        result.rawCaptureState = status.rawCaptureState;
        result.rawCaptureAccessUnits = status.rawCaptureAccessUnits;
        result.rawCaptureKeyframes = status.rawCaptureKeyframes;
        result.rawCaptureBytes = status.rawCaptureBytes;
        result.rawCaptureElapsedMs = status.rawCaptureElapsedMs;

        if (status.rawCaptureState == StreamWorker::RawCaptureState::Complete ||
            status.rawCaptureState == StreamWorker::RawCaptureState::Interrupted ||
            status.rawCaptureState == StreamWorker::RawCaptureState::Failed) {
            result.state = QualityProfileTestResult::State::Complete;
            result.message = status.rawCaptureMessage.empty()
                                 ? "The raw capture ended without a result."
                                 : status.rawCaptureMessage;
            if (result.rawCaptureBytes > 0 && !result.rawCaptureFile.empty()) {
                const std::filesystem::path capturePath =
                    app.config().recordingsDirectory() / "Raw captures" / result.rawCaptureFile;
                test.rawCaptureAnalysisProfile = test.activeProfile;
                try {
                    test.rawCaptureAnalysisTask.start(
                        [capturePath] { return analyzeRawVideoFile(capturePath); });
                } catch (const std::system_error& error) {
                    result.rawCaptureAnalysis.error =
                        std::format("Could not start local analysis: {}", error.what());
                    test.rawCaptureAnalysisProfile = -1;
                }
            }
            test.activeProfile = -1;
            test.rawCapture = false;
            test.rawCaptureStopRequested = false;
        }
        return;
    }

    if (std::chrono::steady_clock::now() < test.deadline) {
        return;
    }

    result.state = QualityProfileTestResult::State::Complete;
    if (result.resolutions.empty()) {
        result.message = status.state == StreamState::Failed && !status.message.empty()
                             ? status.message
                             : "No decoded frame in 30 seconds";
    } else {
        result.message = "Measured";
    }
    test.activeProfile = -1;
}

void cancelQualityProfileTest(App& app, CameraStream& stream) {
    QualityProfileTest& test = stream.qualityProfileTest;
    if (test.rawCapture && stream.worker) {
        app.stopRawVideoCapture(stream);
    }
    if (test.started && stream.config.quality != test.originalQuality) {
        stream.config.quality = test.originalQuality;
        app.restartStream(stream);
    }
    test = {};
}

bool applyQualityProfile(App& app, CameraStream& stream, size_t profile, std::string& error) {
    if (profile >= kNumberedQualities.size()) {
        error = "The selected profile is invalid.";
        return false;
    }

    CameraConfig* stored =
        app.config().findCamera(stream.config.did, stream.config.channel);
    if (stored == nullptr) {
        error = "This camera is no longer in the saved camera list.";
        return false;
    }

    const std::string quality = kNumberedQualities[profile];
    const std::string previous = stored->quality;
    stored->quality = quality;
    if (!app.config().save()) {
        stored->quality = previous;
        error = "Could not save the selected profile to config.json.";
        return false;
    }

    if (stream.config.quality != quality) {
        stream.config.quality = quality;
        app.restartStream(stream);
    }
    return true;
}

void drawQualityProfileTestPopup(App& app, CameraStream& stream) {
    QualityProfileTest& test = stream.qualityProfileTest;
    if (!test.open) {
        return;
    }

    updateQualityProfileTest(app, stream);

    bool popupOpen = test.open;
    bool closeRequested = false;
    bool applied = false;
    bool reopenForCaptureStop = false;
    int profileToApply = -1;
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(1000, 720));
    const bool popupVisible = ImGui::BeginPopupModal(
        i18n::tr("Test quality profiles"), &popupOpen, ImGuiWindowFlags_AlwaysAutoResize);
    if (popupVisible) {
        ImGui::TextWrapped("%s", i18n::tr(
            "Test measures decoding for 30 seconds. Capture writes up to 10 seconds or 32 MiB of "
            "raw H.265 from a fresh stream. Only this camera restarts; saved quality is unchanged "
            "until you choose Use."));
        ImGui::TextColored(theme::kMuted, "%s",
                           i18n::tr("Sizes come from decoded frames and may reflect incorrect H.265 SPS "
                           "dimensions."));
        ImGui::TextColored(
            theme::kMuted, "%s",
            i18n::tr("The .h265 file may contain private camera video. It stays on this PC; do not upload "
            "it. Share only the copied text results."));
        ImGui::Separator();

        if (test.activeProfile >= 0) {
            const auto now = std::chrono::steady_clock::now();
            const double total = static_cast<double>(kQualityProfileTestDuration.count());
            const double remaining = std::chrono::duration<double>(test.deadline - now).count();
            const StreamWorker::Status status = stream.worker->status();
            const bool captureStarted =
                test.rawCapture &&
                status.rawCaptureState == StreamWorker::RawCaptureState::Capturing;
            const double progressDuration =
                captureStarted
                    ? static_cast<double>(StreamWorker::kRawCaptureDuration.count())
                    : total;
            const double elapsed =
                captureStarted ? static_cast<double>(status.rawCaptureElapsedMs) / 1000.0
                               : total - remaining;
            const float progress =
                static_cast<float>(std::clamp(elapsed / progressDuration, 0.0, 1.0));
            const std::string statusMessage =
                test.rawCapture
                    ? (status.rawCaptureMessage.empty() ? i18n::tr("Waiting for camera packets")
                                                        : status.rawCaptureMessage)
                    : (status.message.empty() ? i18n::tr(streamStateName(status.state)) : status.message);
            ImGui::Text(test.rawCapture ? i18n::tr("Capturing profile %s: %s") : i18n::tr("Testing profile %s: %s"),
                        kNumberedQualities[static_cast<size_t>(test.activeProfile)],
                        statusMessage.c_str());
            ImGui::ProgressBar(progress, ImVec2(-1, 0));
            if (test.rawCapture) {
                ImGui::Text(i18n::tr("Raw capture: %llu access units, %llu keyframes, %llu bytes, %.1f "
                                     "seconds"),
                            static_cast<unsigned long long>(status.rawCaptureAccessUnits),
                            static_cast<unsigned long long>(status.rawCaptureKeyframes),
                            static_cast<unsigned long long>(status.rawCaptureBytes),
                            static_cast<double>(status.rawCaptureElapsedMs) / 1000.0);
                if (!status.rawCaptureFile.empty()) {
                    ImGui::Text(i18n::tr("File: %s"), status.rawCaptureFile.c_str());
                }
                if (!test.rawCaptureStopRequested && ImGui::Button(i18n::tr("Stop capture"))) {
                    app.stopRawVideoCapture(stream);
                    test.rawCaptureStopRequested = true;
                }
                if (test.rawCaptureStopRequested) {
                    ImGui::SameLine();
                    ImGui::TextColored(theme::kMuted, "%s",
                                       i18n::tr("Waiting for the current packet to finish."));
                }
            } else if (ImGui::Button(i18n::tr("Stop this profile"))) {
                QualityProfileTestResult& result =
                    test.results[static_cast<size_t>(test.activeProfile)];
                result.state = QualityProfileTestResult::State::Complete;
                result.message = result.resolutions.empty() ? "Stopped before decoding"
                                                            : "Stopped";
                test.activeProfile = -1;
            }
        } else {
            ImGui::TextUnformatted(i18n::tr("Choose a profile to test, then wait for its result."));
        }

        if (ImGui::BeginTable("##qualityProfileResults", 6,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(i18n::tr("Profile"), ImGuiTableColumnFlags_WidthStretch, 0.12f);
            ImGui::TableSetupColumn(i18n::tr("Decoded sizes"), ImGuiTableColumnFlags_WidthStretch, 0.28f);
            ImGui::TableSetupColumn(i18n::tr("Codec"), ImGuiTableColumnFlags_WidthStretch, 0.12f);
            ImGui::TableSetupColumn(i18n::tr("Transport"), ImGuiTableColumnFlags_WidthStretch, 0.18f);
            ImGui::TableSetupColumn(i18n::tr("Result"), ImGuiTableColumnFlags_WidthStretch, 0.16f);
            ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthStretch, 0.16f);
            ImGui::TableHeadersRow();

            for (size_t i = 0; i < test.results.size(); ++i) {
                const QualityProfileTestResult& result = test.results[i];
                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(0);
                ImGui::Text(i18n::tr("Profile %s"), kNumberedQualities[i]);

                ImGui::TableSetColumnIndex(1);
                const std::string resolutions = resolutionSummary(result);
                ImGui::TextUnformatted(resolutions.empty() ? "-" : resolutions.c_str());

                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(result.codec.empty() ? "-" : result.codec.c_str());

                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(result.protocol.empty() ? "-" : result.protocol.c_str());

                ImGui::TableSetColumnIndex(4);
                const bool analysisPending =
                    test.rawCaptureAnalysisProfile == static_cast<int>(i) &&
                    test.rawCaptureAnalysisTask.busy();
                const char* resultLabel = "Not tested";
                if (analysisPending) {
                    resultLabel = "Analyzing";
                } else if (result.state == QualityProfileTestResult::State::Testing) {
                    resultLabel = "Testing";
                } else if (result.state == QualityProfileTestResult::State::Complete) {
                    if (result.rawCapture) {
                        switch (result.rawCaptureState) {
                        case StreamWorker::RawCaptureState::Complete:
                            resultLabel =
                                result.rawCaptureBytes > 0 ? "Captured" : "No data";
                            break;
                        case StreamWorker::RawCaptureState::Interrupted:
                            resultLabel = "Incomplete";
                            break;
                        case StreamWorker::RawCaptureState::Failed:
                            resultLabel = "Capture failed";
                            break;
                        case StreamWorker::RawCaptureState::Waiting:
                        case StreamWorker::RawCaptureState::Capturing:
                            resultLabel = "Capturing";
                            break;
                        case StreamWorker::RawCaptureState::Idle:
                            resultLabel = "Capture failed";
                            break;
                        }
                    } else {
                        resultLabel = result.message.empty() ? "Complete"
                                                             : result.message.c_str();
                    }
                }
                ImGui::TextUnformatted(i18n::tr(resultLabel));
                if (result.rawCaptureBytes > 0 && !result.rawCaptureFile.empty()) {
                    std::string tooltip =
                        std::format("File: {}\n{}", result.rawCaptureFile, result.message);
                    if (analysisPending) {
                        tooltip += "\nAnalyzing locally with FFmpeg.";
                    } else if (result.rawCaptureAnalysis.complete ||
                               !result.rawCaptureAnalysis.error.empty()) {
                        tooltip += "\n" + rawVideoAnalysisReport(result.rawCaptureAnalysis);
                    }
                    ImGui::SetItemTooltip("%s", tooltip.c_str());
                } else if (!result.message.empty() && result.message != "Measured" &&
                    result.message != "Stopped") {
                    ImGui::SetItemTooltip("%s", result.message.c_str());
                }

                ImGui::TableSetColumnIndex(5);
                ImGui::PushID(static_cast<int>(i));
                ImGui::BeginDisabled(test.activeProfile >= 0 ||
                                     test.rawCaptureAnalysisTask.busy());
                if (ImGui::SmallButton(i18n::tr("Test"))) {
                    beginQualityProfileTest(app, stream, i);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(i18n::tr("Capture"))) {
                    beginQualityProfileTest(app, stream, i, true);
                }
                ImGui::SameLine();
                ImGui::BeginDisabled(result.state != QualityProfileTestResult::State::Complete ||
                                     result.resolutions.empty());
                if (ImGui::SmallButton(i18n::tr("Use"))) {
                    profileToApply = static_cast<int>(i);
                }
                ImGui::EndDisabled();
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        if (profileToApply >= 0) {
            applied = applyQualityProfile(app, stream, static_cast<size_t>(profileToApply),
                                          test.error);
            closeRequested = applied;
        }

        bool hasResult = std::any_of(
            test.results.begin(), test.results.end(), [](const QualityProfileTestResult& result) {
                return result.state == QualityProfileTestResult::State::Complete;
            });
        ImGui::BeginDisabled(!hasResult || test.rawCaptureAnalysisTask.busy());
        if (ImGui::Button(i18n::tr("Copy results"))) {
            std::string report =
                "Raw .h265 files may contain private camera video. Do not share the video file; "
                "share only this text output. Analysis runs locally in the app.\n";
            report +=
                "Profile\tDecoded sizes\tCodec\tTransport\tResult\tCapture file\tBytes\tAccess "
                "units\tKeyframes\tDuration ms\n";
            for (size_t i = 0; i < test.results.size(); ++i) {
                const QualityProfileTestResult& result = test.results[i];
                if (result.state != QualityProfileTestResult::State::Complete) {
                    continue;
                }
                const std::string resolutions = resolutionSummary(result);
                const std::string captureFile =
                    result.rawCaptureBytes > 0 ? result.rawCaptureFile : "-";
                report += std::format(
                    "{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", kNumberedQualities[i],
                    resolutions.empty() ? "-" : resolutions,
                    result.codec.empty() ? "-" : result.codec,
                    result.protocol.empty() ? "-" : result.protocol,
                    result.message.empty() ? "Complete" : result.message, captureFile,
                    result.rawCaptureBytes, result.rawCaptureAccessUnits,
                    result.rawCaptureKeyframes, result.rawCaptureElapsedMs);
                if (result.rawCaptureBytes > 0 && !result.rawCaptureFile.empty()) {
                    report += rawVideoAnalysisReport(result.rawCaptureAnalysis);
                    report += '\n';
                }
            }
            ImGui::SetClipboardText(report.c_str());
            test.copied = true;
        }
        ImGui::EndDisabled();
        if (test.copied) {
            ImGui::SameLine();
            ImGui::TextColored(theme::kLive, "%s", i18n::tr("Copied"));
        }
        const bool hasCapture = std::any_of(
            test.results.begin(), test.results.end(),
            [](const QualityProfileTestResult& result) { return result.rawCaptureBytes > 0; });
        if (hasCapture) {
            ImGui::SameLine();
            if (ImGui::Button(i18n::tr("Open recordings folder"))) {
                app.openRecordingsFolder();
            }
        }

        ImGui::SameLine();
        if (ImGui::Button(i18n::tr("Close and restore"))) {
            closeRequested = true;
        }
        if (!test.error.empty()) {
            ImGui::TextColored(theme::kFailed, "%s", test.error.c_str());
        }
        if ((closeRequested || !popupOpen) && test.rawCapture &&
            test.activeProfile >= 0) {
            app.stopRawVideoCapture(stream);
            test.rawCaptureStopRequested = true;
            closeRequested = false;
            popupOpen = true;
            reopenForCaptureStop = true;
        }
        if (closeRequested) {
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    if (reopenForCaptureStop) {
        ImGui::OpenPopup(i18n::tr("Test quality profiles"));
    }

    if (closeRequested || !popupOpen || !popupVisible) {
        if (applied) {
            test = {};
        } else {
            cancelQualityProfileTest(app, stream);
        }
    }
}

void drawConfiguredCameras(App& app, bool advanced) {
    ImGui::SeparatorText(i18n::tr("On the grid"));

    auto& streams = app.streams();
    if (streams.empty()) {
        ImGui::TextColored(theme::kMuted, i18n::tr("Nothing added yet."));
        return;
    }

    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                       ImGuiTableFlags_SizingStretchProp;

    if (!ImGui::BeginTable("##configured", 8, kFlags)) {
        return;
    }

    ImGui::TableSetupColumn(i18n::tr("Camera"), ImGuiTableColumnFlags_WidthStretch, 0.30f);
    ImGui::TableSetupColumn(i18n::tr("Address"), ImGuiTableColumnFlags_WidthStretch, 0.16f);
    ImGui::TableSetupColumn(i18n::tr("Quality"), ImGuiTableColumnFlags_WidthStretch, 0.16f);
    ImGui::TableSetupColumn(i18n::tr("Transport"), ImGuiTableColumnFlags_WidthStretch, 0.14f);
    ImGui::TableSetupColumn(i18n::spanish ? "Conexion" : "Connection", ImGuiTableColumnFlags_WidthStretch, 0.13f);
    ImGui::TableSetupColumn(i18n::spanish ? "Calidad remota" : "Online quality", ImGuiTableColumnFlags_WidthStretch, 0.12f);
    ImGui::TableSetupColumn(i18n::tr("State"), ImGuiTableColumnFlags_WidthStretch, 0.14f);
    ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthStretch, 0.14f);
    ImGui::TableHeadersRow();

    std::optional<size_t> removing;
    const bool qualityProfileTestOpen = std::any_of(
        streams.begin(), streams.end(), [](const auto& stream) {
            return stream->qualityProfileTest.open;
        });

    for (size_t i = 0; i < streams.size(); ++i) {
        CameraStream& stream = *streams[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::TableNextRow();

        const StreamWorker::Status status =
            stream.worker ? stream.worker->status() : StreamWorker::Status{};

        ImGui::TableSetColumnIndex(0);
        ImGui::AlignTextToFramePadding();
        bool enabled = stream.config.enabled;
        if (ImGui::Checkbox("##enabled", &enabled)) {
            stream.config.enabled = enabled;
            if (CameraConfig* stored =
                    app.config().findCamera(stream.config.did, stream.config.channel)) {
                stored->enabled = enabled;
            }
            app.config().save();
            app.restartStream(stream);
        }
        ImGui::SetItemTooltip(i18n::tr("Stream this camera"));
        ImGui::SameLine();
        ImGui::TextUnformatted(stream.config.label().c_str());

        ImGui::TableSetColumnIndex(1);
        ImGui::AlignTextToFramePadding();
        if (status.protocol == "cs2-relay" || stream.config.connection == "online") {
            ImGui::TextColored(theme::kAccent, "CS2 / P2P");
        } else if (hasAddress(status.host)) {
            // Found on the network, so this is where it really is.
            ImGui::TextColored(theme::kMuted, "%s", status.host.c_str());
        } else if (hasAddress(stream.config.ip)) {
            ImGui::TextColored(theme::kMuted, "%s", stream.config.ip.c_str());
        } else {
            ImGui::TextColored(theme::kPending, i18n::tr("searching"));
            ImGui::SetItemTooltip("%s", i18n::tr(
                "Xiaomi does not know this camera's address, so it is found by its "
                "hardware address on the local network."));
        }

        ImGui::TableSetColumnIndex(2);
        ImGui::SetNextItemWidth(-1.0f);
        bool openQualityProfileTest = false;
        if (ImGui::BeginCombo("##quality", qualityLabel(stream.config.quality).c_str())) {
            const auto choose = [&app, &stream](const char* code) {
                if (stream.config.quality == code) {
                    return;
                }
                stream.config.quality = code;
                if (CameraConfig* stored =
                        app.config().findCamera(stream.config.did, stream.config.channel)) {
                    stored->quality = code;
                }
                app.config().save();
                app.restartStream(stream);
            };

            for (const char* code : kNamedQualities) {
                if (ImGui::Selectable(qualityLabel(code).c_str(), stream.config.quality == code)) {
                    choose(code);
                }
            }

            ImGui::SeparatorText(i18n::tr("Override"));
            ImGui::SetItemTooltip("%s", i18n::tr(
                "Use if High gives no picture or the wrong lens on this model"));

            for (const char* code : kNumberedQualities) {
                if (ImGui::Selectable(qualityLabel(code).c_str(), stream.config.quality == code)) {
                    choose(code);
                }
            }

            if (advanced) {
            ImGui::Separator();
            const bool canTestProfiles =
                !qualityProfileTestOpen && stream.config.connection == "local" && stream.config.enabled && stream.worker &&
                stream.worker->running() && !app.recording(stream) &&
                !app.globalRecordingActive() && !app.cameraDiagnostics().busy();
            ImGui::BeginDisabled(!canTestProfiles);
            if (ImGui::Selectable(i18n::tr("Test numbered profiles..."), false)) {
                openQualityProfileTest = true;
            }
            ImGui::EndDisabled();
            if (!canTestProfiles) {
                ImGui::SetItemTooltip("%s", i18n::tr(
                    "Enable this camera and stop recordings before testing profiles."));
            }

            }
            ImGui::EndCombo();
        }
        if (openQualityProfileTest) {
            QualityProfileTest& test = stream.qualityProfileTest;
            test = {};
            test.open = true;
            test.originalQuality = stream.config.quality;
            ImGui::OpenPopup(i18n::tr("Test quality profiles"));
        }

        ImGui::TableSetColumnIndex(3);
        ImGui::SetNextItemWidth(-1.0f);
        constexpr std::array<const char*, 3> kTransports{"", "udp", "tcp"};
        const char* transportLabel =
            stream.config.transport.empty() ? i18n::tr("Automatic") : stream.config.transport.c_str();
        if (ImGui::BeginCombo("##transport", transportLabel)) {
            for (const char* code : kTransports) {
                const bool selected = stream.config.transport == code;
                if (ImGui::Selectable(*code == '\0' ? i18n::tr("Automatic") : code, selected)) {
                    stream.config.transport = code;
                    if (CameraConfig* stored =
                            app.config().findCamera(stream.config.did, stream.config.channel)) {
                        stored->transport = code;
                    }
                    app.config().save();
                    app.restartStream(stream);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip(i18n::tr("The camera normally picks this. Force TCP if UDP is blocked."));

        ImGui::TableSetColumnIndex(4);
        const bool canChangeConnection = supportsRemoteCs2(stream.config.model) &&
            !qualityProfileTestOpen && !app.globalRecordingActive() && !app.recording(stream) &&
            !app.cameraDiagnostics().busy();
        ImGui::BeginDisabled(!canChangeConnection);
        auto connectionLabel = [](const std::string& value) {
            return value == "online" ? "Online (CS2)" :
                value == "auto" ? (i18n::spanish ? "Auto (LAN/P2P)" : "Auto (LAN/P2P)") : "Local";
        };
        auto saveRemote = [&](const std::string& connection, const std::string& remoteQuality, bool remoteAudio) {
            if (auto* stored = app.config().findCamera(stream.config.did, stream.config.channel)) {
                const auto oldMode = stored->connection;
                const auto oldQuality = stored->remoteQuality;
                const bool oldAudio = stored->remoteAudio;
                stored->connection = connection;
                stored->remoteQuality = remoteQuality;
                stored->remoteAudio = remoteAudio;
                if (!app.config().save()) {
                    stored->connection = oldMode;
                    stored->remoteQuality = oldQuality;
                    stored->remoteAudio = oldAudio;
                    XV_WARN("Could not save remote connection settings");
                    return;
                }
                stream.config.connection = connection;
                stream.config.remoteQuality = remoteQuality;
                stream.config.remoteAudio = remoteAudio;
                app.restartStream(stream);
            }
        };
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##connection", connectionLabel(stream.config.connection))) {
            for (const char* mode : {"local", "online", "auto"}) {
                const bool selected = stream.config.connection == mode;
                if (ImGui::Selectable(connectionLabel(mode), selected) && !selected)
                    saveRemote(mode, std::string(stream.config.remoteQuality), stream.config.remoteAudio);
            }
            if (advanced && stream.config.connection == "auto" && stream.config.enabled) {
                ImGui::Separator();
                if (ImGui::Selectable(i18n::spanish ? "Probar retorno a LAN" : "Test Auto return", false))
                    app.testAutoReturn(stream);
                ImGui::SetItemTooltip("%s", i18n::spanish
                    ? "Prueba puntual: inicia por CS2 y vuelve a LAN si confirma la camara."
                    : "One-shot test: start through CS2, then return to LAN if the camera is confirmed.");
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", i18n::spanish
            ? "Online: solo relay CS2, sin LAN. Auto: LAN primero, CS2 si falla el video; vuelve a LAN tras confirmar la camara."
            : "Online: CS2 relay only, no LAN. Auto: LAN first, CS2 on video failure, returns to LAN once the camera is confirmed.");

        ImGui::TableSetColumnIndex(5);
        ImGui::BeginDisabled(!canChangeConnection || stream.config.connection == "local");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##remotequality", stream.config.remoteQuality == "hd" ?
                              (i18n::spanish ? "Alta (exp.)" : "High (exp.)") : "SD")) {
            for (const char* q : {"sd", "hd"}) {
                const bool selected = stream.config.remoteQuality == q;
                const char* label = *q == 'h' ? (i18n::spanish ? "Alta (exp.)" : "High (exp.)") : "SD";
                if (ImGui::Selectable(label, selected) && !selected)
                    saveRemote(std::string(stream.config.connection), q, stream.config.remoteAudio);
            }
            ImGui::EndCombo();
        }
        bool remoteAudio = stream.config.remoteAudio;
        if (ImGui::Checkbox(i18n::spanish ? "Audio remoto" : "Online audio", &remoteAudio))
            saveRemote(std::string(stream.config.connection), std::string(stream.config.remoteQuality), remoteAudio);
        ImGui::SetItemTooltip("%s", i18n::spanish
            ? "Experimental. Solicita audio de la camara por CS2; no activa el microfono del PC."
            : "Experimental. Requests camera audio via CS2; does not activate the PC microphone.");
        ImGui::EndDisabled();

        ImGui::TableSetColumnIndex(6);
        ImGui::AlignTextToFramePadding();
        if (status.protocol == "cs2-relay" && status.state == StreamState::Streaming)
            ImGui::TextColored(theme::kLive, "Online CS2");
        else
            ui::statusBadge(i18n::tr(streamStateName(status.state)), static_cast<int>(status.state));
        if (!status.message.empty()) {
            ImGui::SetItemTooltip("%s", status.message.c_str());
        }

        ImGui::TableSetColumnIndex(7);
        if (ImGui::SmallButton(i18n::tr("Reconnect"))) {
            app.restartStream(stream);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(i18n::tr("Remove"))) {
            removing = i;
        }

        drawQualityProfileTestPopup(app, stream);

        ImGui::PopID();
    }

    ImGui::EndTable();

    if (removing.has_value()) {
        app.removeCamera(*removing);
    }
}

void drawDiscoveredDevices(App& app) {
    ImGui::SeparatorText(i18n::tr("Found for your account"));

    if (app.devicesBusy()) {
        ImGui::TextColored(theme::kPending, i18n::tr("Asking Xiaomi for your devices..."));
        return;
    }

    if (!app.deviceError().empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kFailed);
        ImGui::TextWrapped("%s", app.deviceError().c_str());
        ImGui::PopStyleColor();
        return;
    }

    auto& devices = app.devices();
    if (devices.empty()) {
        ImGui::TextColored(theme::kMuted,
                           i18n::tr("No cameras found. Press Refresh, and check that the region matches "
                           "the one your Mi Home app uses."));
        return;
    }

    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                       ImGuiTableFlags_SizingStretchProp;

    if (!ImGui::BeginTable("##discovered", 4, kFlags)) {
        return;
    }

    ImGui::TableSetupColumn(i18n::tr("Name"), ImGuiTableColumnFlags_WidthStretch, 0.30f);
    ImGui::TableSetupColumn(i18n::tr("Model"), ImGuiTableColumnFlags_WidthStretch, 0.26f);
    ImGui::TableSetupColumn(i18n::tr("Address"), ImGuiTableColumnFlags_WidthStretch, 0.18f);
    ImGui::TableSetupColumn("##add", ImGuiTableColumnFlags_WidthStretch, 0.26f);
    ImGui::TableHeadersRow();

    for (size_t i = 0; i < devices.size(); ++i) {
        const DiscoveredDevice& device = devices[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::TableNextRow();

        ImGui::TableSetColumnIndex(0);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(device.name.empty() ? device.did.c_str() : device.name.c_str());

        ImGui::TableSetColumnIndex(1);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(theme::kMuted, "%s", device.model.c_str());

        ImGui::TableSetColumnIndex(2);
        ImGui::AlignTextToFramePadding();
        if (hasAddress(device.ip)) {
            ImGui::TextColored(theme::kMuted, "%s", device.ip.c_str());
        } else {
            ImGui::TextColored(theme::kPending, i18n::tr("not reported"));
            ImGui::SetItemTooltip("%s", i18n::tr(
                "Xiaomi does not know where this camera is. It will be looked up by its "
                "hardware address on the local network when it is opened."));
        }

        ImGui::TableSetColumnIndex(3);

        const bool dual = offersSecondLiveLens(device.model);
        const bool primaryAdded = app.config().findCamera(device.did, "") != nullptr;

        if (dual) {
            ImGui::BeginDisabled(primaryAdded);
            if (ImGui::SmallButton(i18n::tr("Add lens 1"))) {
                app.addCamera(device, "");
            }
            ImGui::EndDisabled();

            const float need = ImGui::CalcTextSize(i18n::tr("Add lens 2")).x +
                               2 * ImGui::GetStyle().FramePadding.x;
            if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + need <=
                ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) {
                ImGui::SameLine();
            }
            const bool secondaryAdded = app.config().findCamera(device.did, "1") != nullptr;
            ImGui::BeginDisabled(secondaryAdded);
            if (ImGui::SmallButton(i18n::tr("Add lens 2"))) {
                app.addCamera(device, "1");
            }
            ImGui::EndDisabled();
        } else {
            ImGui::BeginDisabled(primaryAdded);
            if (ImGui::SmallButton(primaryAdded ? i18n::tr("Added") : i18n::tr("Add to grid"))) {
                app.addCamera(device, "");
            }
            ImGui::EndDisabled();
        }

        ImGui::PopID();
    }

    ImGui::EndTable();
}

} // namespace

// This view only reads summaries cached during ordinary MISS negotiation.
// Each camera may have several tiles. Never log account, DID or raw vendor data.
static void drawTransportFacts(App& app){
    const bool es=i18n::spanish;
    if(!ImGui::CollapsingHeader(es?"Diagnostico P2P de Xiaomi":"Xiaomi P2P diagnostics",ImGuiTreeNodeFlags_DefaultOpen)) return;
    ImGui::TextWrapped("%s",es?"Ultima respuesta MISS por camara. Solo indica campos recibidos. Prueba CS2 experimental por lente.":"Latest MISS reply per camera. Field presence only. Experimental CS2 test per lens.");
    struct Row {Json data; uint64_t checked=0;};
    static std::map<std::string,Row> rows;
    static std::string user;
    if(user!=app.config().account.userId){rows.clear();user=app.config().account.userId;}
    const bool refresh=ImGui::SmallButton(es?"Releer datos locales":"Refresh cached data");
    std::map<std::string,bool> seen;
    const auto now=GetTickCount64();
    if(!ImGui::BeginTable("##p2pfacts",8,ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerV)) return;
    ImGui::TableSetupColumn(es?"Modelo":"Model",ImGuiTableColumnFlags_WidthStretch,2.f);
    ImGui::TableSetupColumn(es?"Proveedor":"Vendor");
    ImGui::TableSetupColumn("P2P ID");
    ImGui::TableSetupColumn(es?"Parametros":"Parameters");
    ImGui::TableSetupColumn(es?"Servidor":"Server");
    ImGui::TableSetupColumn("Relay / TURN");
    ImGui::TableSetupColumn("init_string");
    ImGui::TableSetupColumn(es?"Campos (sin valores)":"Fields (no values)",ImGuiTableColumnFlags_WidthStretch,3.8f);
    ImGui::TableHeadersRow();
    for(const auto& c:app.config().cameras){
        if(c.did.empty() || user.empty() || !seen.emplace(c.did,true).second)continue;
        auto& row=rows[c.did];
        if(refresh || !row.checked || now-row.checked>=3000){
            row.checked=now;
            const auto answer=Bridge::instance().call("device.transportFacts",Json{{"user_id",user},{"did",c.did}});
            Json data=answer.value("available",false)?answer.at("facts"):Json{};
            if(data.is_object() && (refresh || row.data!=data)){
                auto model=(c.model=="chuangmi.camera.072ae2"?"C300-Dual":
                    c.model=="chuangmi.camera.075ae1"?"CW100-Dual":
                    c.model=="isa.camera.hlc8a"?"CW400":
                    c.model=="chuangmi.camera.021a04"?"2K-Pro":"other");
                XV_INFO("P2P facts model={} vendor={} peer={} params={} server={} relay={} signed={} init={} peer_format={} fields=[{}]",
                  model,data.value("vendor",std::string{}),data.value("peer",false),data.value("params",0),
                  data.value("server",false),data.value("relay",false),data.value("signed",false),
                  data.value("init_present",false),data.value("peer_format",false),data.value("fields",std::string{}));
            }
            row.data=std::move(data);
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();ImGui::TextUnformatted(c.model.c_str());
        const auto& d=row.data;
        ImGui::TableNextColumn();
        if(!d.is_object()){ImGui::TextDisabled("%s",es?"Sin datos":"No data");continue;}
        ImGui::TextUnformatted(d.value("vendor",std::string{}).c_str());
        const auto flag=[&](const char* key){
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(d.value(key,false)?(es?"Si":"Yes"):"-");
        };
        flag("peer");
        ImGui::TableNextColumn();ImGui::Text("%d",d.value("params",0));
        flag("server");flag("relay");flag("init_present");
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s",d.value("fields",std::string{}).c_str());
    }
    ImGui::EndTable();
}
static void leaveCameraTests(App& app) {
    if (!cameraTestsMode) return;
    cameraTestsMode=false;
    relaycheck::check().clear(false);
    if (!remote::grid.owns) remote::close(false);
    for (auto& stream : app.streams()) {
        if (stream->qualityProfileTest.open) cancelQualityProfileTest(app,*stream);
    }
}
void requestCameraManagement(App& app) {
    leaveCameraTests(app);
    app.setScreen(Screen::Cameras);
}
void requestCameraTests(App& app) {
    cameraTestsMode=true;
    app.setScreen(Screen::Cameras);
}
bool cameraTestsOpen() { return cameraTestsMode; }
void drawCamerasView(App& app) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
    ImGui::BeginChild("##camerasroot", ImVec2(0, 0), ImGuiChildFlags_None);

    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
    ImGui::TextUnformatted(cameraTestsMode ? (i18n::spanish ? "Pruebas avanzadas" : "Advanced tests") : i18n::tr("Cameras"));
    ImGui::PopFont();

    ImGui::SameLine();
    ImGui::Dummy(ImVec2(16, 0));
    ImGui::SameLine();

    if (!cameraTestsMode) {
    ImGui::BeginDisabled(app.devicesBusy());
    if (ImGui::Button(i18n::tr("Refresh from account"))) {
        app.refreshDevices();
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Button(i18n::tr("Back to grid"))) {
        app.setScreen(Screen::Grid);
    }

    } else {
        if (ImGui::Button(i18n::spanish ? "Volver a camaras" : "Back to cameras")) leaveCameraTests(app);
        ImGui::SameLine();
        ImGui::TextDisabled("%s",i18n::spanish ? "Solo para diagnostico y desarrollo." : "Diagnostics and development only.");
    }
    ImGui::Dummy(ImVec2(0, 10));

    if (cameraTestsMode) {
    ImGui::BeginDisabled(app.sdPlayer().running());
    bool native=SdPlayer::nativeChoice.load();
    if(ImGui::Checkbox(i18n::spanish?"microSD dual nativa (experimental, canales 0/10)":"Native dual microSD (experimental, channels 0/10)",&native))
        SdPlayer::nativeChoice=native;
    ImGui::EndDisabled();
    relaycheck::check().panel(app);
    drawTransportFacts(app);
    remote::panel(app);
    }
    drawConfiguredCameras(app,cameraTestsMode);
    ImGui::Dummy(ImVec2(0, 16));
    if (!cameraTestsMode) drawDiscoveredDevices(app);



    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void maintainCloudPreview(App& app) {
    if (app.screen()!=Screen::Cameras) leaveCameraTests(app);
    remote::maintain(app);
    if (!cameraTestsMode) {
        relaycheck::check().clear(false);
        if (!remote::grid.owns && app.screen()==Screen::Cameras) remote::close(false);
    }
}
bool drawCloudTile(App& app, CameraStream& s,bool live,float w,float h){return remote::tile(app,s,live,w,h);}
void closeCloudPreview(bool wait) { relaycheck::check().clear(wait);remote::close(wait); }
} // namespace xv
