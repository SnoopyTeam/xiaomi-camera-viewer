#include "media/AutomationPolicy.h"
#include "media/ContinuousRecording.h"
#include "media/LiveWake.h"
#include "media/StreamWorker.h"
#include "media/Voice.h"

#include <algorithm>
#include <exception>
#include <format>
#include <string_view>

#include "app/Log.h"
#include "media/AudioFormat.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace xv {
namespace {

using namespace std::chrono_literals;

// Reconnect backoff. Cameras drop sessions routinely (another client connects,
// the radio hiccups), so the first retry is quick and only sustained failure
// slows things down.
constexpr auto kMinBackoff = 1s;
constexpr auto kMaxBackoff = 30s;

std::chrono::seconds backoffFor(int attempt) {
    auto delay = kMinBackoff * (1 << std::min(attempt, 5));
    return std::min(std::chrono::duration_cast<std::chrono::seconds>(delay), kMaxBackoff);
}

// How long a pan/tilt hold survives without being renewed. The pad renews it
// every frame it is drawn, so this only has to outlast a slow frame.
constexpr auto kPtzHoldTimeout = 500ms;

} // namespace

const char* streamStateName(StreamState state) {
    switch (state) {
    case StreamState::Idle: return "Idle";
    case StreamState::Connecting: return "Connecting";
    case StreamState::Streaming: return "Live";
    case StreamState::Reconnecting: return "Reconnecting";
    case StreamState::Failed: return "Failed";
    }
    return "?";
}

StreamWorker::~StreamWorker() {
    stop();
}

void StreamWorker::start(D3D11Context& gpu, CameraConfig camera, AccountConfig account,
                         std::optional<std::filesystem::path> rawCapturePath) {
    startImpl(gpu, std::move(camera), std::move(account), std::move(rawCapturePath), false);
}

void StreamWorker::startAutoReturnTest(D3D11Context& gpu, CameraConfig camera, AccountConfig account) {
    if (camera.connection != "auto") return;
    startImpl(gpu, std::move(camera), std::move(account), std::nullopt, true);
}

void StreamWorker::startImpl(D3D11Context& gpu, CameraConfig camera, AccountConfig account,
                             std::optional<std::filesystem::path> rawCapturePath, bool firstRelay) {
    stop();

    camera_ = std::move(camera);
    account_ = std::move(account);
    rawCapturePath_ = std::move(rawCapturePath);
    rawCaptureDeadline_ =
        rawCapturePath_ ? std::chrono::steady_clock::now() + kRawCaptureStartTimeout
                        : std::chrono::steady_clock::time_point{};
    rawCaptureStopRequested_.store(false, std::memory_order_release);

    {
        std::scoped_lock lock(statusMutex_);
        status_.host.clear();
        status_.protocol.clear();
        status_.codec.clear();
        status_.width = 0;
        status_.height = 0;
        status_.framesDecoded = 0;
        status_.audio.clear();

        if (rawCapturePath_) {
            status_.rawCaptureState = RawCaptureState::Waiting;
            status_.rawCaptureFile = rawCapturePath_->filename().string();
            status_.rawCaptureMessage = "Waiting for the camera stream";
            status_.rawCaptureCodec.clear();
            status_.rawCaptureAccessUnits = 0;
            status_.rawCaptureKeyframes = 0;
            status_.rawCaptureBytes = 0;
            status_.rawCaptureElapsedMs = 0;
        } else if (status_.rawCaptureState == RawCaptureState::Waiting ||
                   status_.rawCaptureState == RawCaptureState::Capturing) {
            status_.rawCaptureState = RawCaptureState::Interrupted;
            status_.rawCaptureMessage = "Stream restarted before capture completed";
        }
    }

    stopping_.store(false, std::memory_order_release);
    permanent_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    setStatus(StreamState::Connecting, "Connecting");

    thread_ = std::thread(&StreamWorker::run, this, &gpu, firstRelay);
    ptzThread_ = std::thread(&StreamWorker::ptzLoop, this);
}

void StreamWorker::stop() {
    voiceUntil_=0;
    if(voiceThread_.joinable()) voiceThread_.join();
    stopping_.store(true, std::memory_order_release);
    ptzSignal_.notify_all();

    if (thread_.joinable()) {
        thread_.join();
    }
    if (ptzThread_.joinable()) {
        ptzThread_.join();
    }

    running_.store(false, std::memory_order_release);

    if (rawCapturePath_) {
        rawCapturePath_.reset();
        rawCaptureStopRequested_.store(false, std::memory_order_release);
        publishRawCaptureStatus(RawCaptureState::Interrupted,
                                "Stream stopped before capture began", "", 0, 0, 0, 0);
    }

    std::scoped_lock lock(frameMutex_);
    if (pendingFrame_ != nullptr) {
        av_frame_free(&pendingFrame_);
    }
}

void StreamWorker::run(D3D11Context* gpu, bool firstRelay) {
    int attempt = 0;
    bool preferRelay = firstRelay;

    const auto expirePendingRawCapture = [this] {
        if (!rawCapturePath_ || std::chrono::steady_clock::now() < rawCaptureDeadline_) {
            return;
        }

        rawCapturePath_.reset();
        rawCaptureStopRequested_.store(false, std::memory_order_release);
        publishRawCaptureStatus(RawCaptureState::Failed,
                                "The stream did not connect before the capture timed out",
                                "", 0, 0, 0, 0);
    };

    while (!stopping_.load(std::memory_order_acquire)) {
        expirePendingRawCapture();
        const bool connected = session(*gpu, preferRelay);
        expirePendingRawCapture();

        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }

        // Some failures are settled facts about the camera rather than bad
        // luck, and retrying them only buries the reason under a reconnect
        // spinner.
        if (permanent_.load(std::memory_order_acquire)) {
            XV_WARN("{}: not retrying, the failure is permanent", camera_.label());
            if (rawCapturePath_) {
                rawCapturePath_.reset();
                publishRawCaptureStatus(
                    RawCaptureState::Failed,
                    "The stream could not connect; no raw capture was started", "", 0, 0, 0, 0);
            }
            running_.store(false, std::memory_order_release);
            return;
        }

        // A session that carried frames before dropping is treated as healthy,
        // so a long-lived stream that blips does not inherit a long backoff.
        attempt = connected ? 0 : attempt + 1;

        const auto delay = backoffFor(attempt);
        {
            std::scoped_lock lock(statusMutex_);
            status_.attempt = attempt;
        }
        setStatus(StreamState::Reconnecting,
                  std::format("Reconnecting in {}s", static_cast<int>(delay.count())));

        // Sleep in slices so stopping stays responsive.
        constexpr auto kSlice = 100ms;
        const auto slices = std::chrono::duration_cast<std::chrono::milliseconds>(delay) / kSlice;
        for (auto i = decltype(slices){0}; i < slices; ++i) {
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            std::this_thread::sleep_for(kSlice);
        }
    }

    running_.store(false, std::memory_order_release);
    setStatus(StreamState::Idle, "Stopped");
}

bool StreamWorker::session(D3D11Context& gpu, bool& preferRelay) {
    motion_.reset();
    preroll_.clear();bufferedEvent_=0;
    const bool automatic = camera_.connection == "auto";
    const bool tryRelay = automatic && preferRelay;
    // A forced relay retry is a one-shot decision. Subsequent failures can
    // negotiate LAN normally, rather than pinning Auto permanently online.
    preferRelay = false;
    {
        std::scoped_lock lock(statusMutex_);
        status_.protocol.clear();
        status_.host.clear();
    }
    setStatus(StreamState::Connecting, "Negotiating with the camera");
    if (tryRelay) XV_INFO("Auto route: model={} lens={} trying relay for this attempt",
                          camera_.model, camera_.channel.empty() ? "0" : camera_.channel);

    Json request{
        {"user_id", account_.userId},
        {"did", camera_.did},
        {"model", camera_.model},
        {"ip", camera_.ip},
        {"channel", camera_.channel},
        {"quality", camera_.quality},
        {"transport", camera_.transport},
        {"connection", camera_.connection},
        {"prefer_relay", tryRelay},
        {"remote_quality", camera_.remoteQuality},
        {"remote_audio", camera_.remoteAudio},
        {"audio", camera_.audio},
    };

    // Logged in full because this is the line that matters when a camera will
    // not connect: model, address and channel are what distinguish a wrong
    // region from an unsupported model from an unreachable host.
    XV_INFO("{}: opening did={} model={} ip={} channel={} quality={} region={}", camera_.label(),
            camera_.did, camera_.model, camera_.ip,
            camera_.channel.empty() ? "0" : camera_.channel,
            camera_.quality.empty() ? "hd" : camera_.quality,
            account_.region.empty() ? "cn" : account_.region);

    Json info;
    Bridge::Stream stream = Bridge::instance().openStream(request, info);
    if (stream == nullptr) {
        const std::string reason = responseError(info);
        XV_WARN("{}: could not open stream: {}", camera_.label(), reason);
        setStatus(StreamState::Failed, reason);
        if (info.value("permanent", false)) {
            permanent_.store(true, std::memory_order_release);
        }
        return false;
    }

    XV_INFO("{}: connected over {} to {} (vendor {})", camera_.label(),
            info.value("protocol", std::string("?")),
            info.value("remote_addr", std::string("?")),
            info.value("vendor", std::string("?")));

    {
        std::scoped_lock lock(statusMutex_);
        status_.host = info.value("host", std::string());
        status_.protocol = info.value("protocol", std::string());
    }
    const bool usingRelay = info.value("protocol", std::string{}) == "cs2-relay";
    if (usingRelay) {
        XV_INFO("Remote audio: model={} lens={} requested={}", camera_.model,
                camera_.channel.empty() ? "0" : camera_.channel, camera_.remoteAudio);
        if (!camera_.remoteAudio) mute();
    }
    setStatus(usingRelay || automatic ? StreamState::Connecting : StreamState::Streaming,
              "Waiting for the first keyframe");

    setCurrentStream(stream);

    std::optional<std::filesystem::path> rawCapturePath = std::move(rawCapturePath_);
    rawCapturePath_.reset();
    const auto rawCaptureDeadline = rawCaptureDeadline_;
    RawVideoCapture rawCapture;
    bool rawCapturePending = rawCapturePath.has_value();
    bool rawCaptureActive = false;
    bool rawCaptureClockStarted = false;
    auto rawCaptureStartedAt = std::chrono::steady_clock::time_point{};
    uint64_t rawCaptureAccessUnits = 0;
    uint64_t rawCaptureKeyframes = 0;
    std::string rawCaptureCodec;

    const auto rawCaptureElapsedMs = [&] {
        if (!rawCaptureClockStarted) {
            return 0;
        }
        return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - rawCaptureStartedAt)
                                    .count());
    };
    const auto finishRawCapture = [&](RawCaptureState state, const std::string& message) {
        if (!rawCapturePending && !rawCaptureActive) {
            return;
        }

        std::string closeError;
        if (!rawCapture.close(closeError)) {
            state = RawCaptureState::Failed;
        }
        const std::string finalMessage = closeError.empty() ? message : closeError;
        publishRawCaptureStatus(state, finalMessage, rawCaptureCodec, rawCaptureAccessUnits,
                                rawCaptureKeyframes, rawCapture.bytesWritten(),
                                rawCaptureElapsedMs());
        rawCapturePending = false;
        rawCaptureActive = false;
    };

    if (rawCapturePending) {
        publishRawCaptureStatus(RawCaptureState::Waiting,
                                "Connected; waiting for H.265 video packets", "", 0, 0, 0, 0);
    }

    VideoDecoder decoder;
    std::vector<uint8_t> buffer;
    XmbFrame meta{};

    // A new session may negotiate a different format, and a recording started
    // in it must describe what this session sends rather than the last one.
    audioCodec_.store(0, std::memory_order_release);
    audioRate_.store(0, std::memory_order_release);
    {
        std::scoped_lock lock(statusMutex_);
        status_.audio.clear();
    }

    bool sawVideo = false;
    bool sawKeyframe = false;
    bool autoVideoGap = false;
    bool returnToLAN = false;
    constexpr auto kAutoVideoTimeout = 15s;
    constexpr auto kAutoPoll = 3s;
    auto lastDecodedActivity = std::chrono::steady_clock::now();
    auto nextAutoPoll = lastDecodedActivity + kAutoPoll;
    uint64_t previousDecoded = 0;
    uint64_t probeChecks = 0;
    bool probeReported = false;

    // Planned route changes must not cut a requested individual recording or
    // an active global recording, even though a genuine disconnect still can.
    const auto canReturnToLAN = [&] {
        if (voiceState_.load() > 0 || recordingRequested() || recorder_.recording() || rawCapturePending || rawCaptureActive)
            return false;
        std::scoped_lock lock(globalRecordMutex_);
        return globalRecorder_ == nullptr || !globalRecorder_->participates(globalVideoId_);
    };

    while (!stopping_.load(std::memory_order_acquire)) {
        if (!Bridge::instance().readFrame(stream, buffer, meta)) {
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (automatic && !rawCapturePending && !rawCaptureActive &&
            now - lastDecodedActivity >= kAutoVideoTimeout) {
            autoVideoGap = true;
            XV_WARN("Auto route: model={} lens={} no decoded video for 15s ({})",
                    camera_.model, camera_.channel.empty() ? "0" : camera_.channel,
                    usingRelay ? "relay" : "LAN");
            break;
        }
        // The Go probe runs independently; this call only reads a fresh
        // result, never blocks waiting for discovery or opens another session.
        if (automatic && usingRelay && sawKeyframe && now >= nextAutoPoll) {
            nextAutoPoll = now + kAutoPoll;
            if (canReturnToLAN()) {
                const auto probe = Bridge::instance().streamCommand(stream, Json{{"method", "auto.lanReady"}});
                if (responseOk(probe)) {
                    const auto checks = probe.value("checks", uint64_t{0});
                    if (!probeReported || checks != probeChecks) {
                        probeReported = true;
                        probeChecks = checks;
                        XV_INFO("Auto LAN probe: model={} lens={} enabled={} checks={} matches={}",
                                camera_.model, camera_.channel.empty() ? "0" : camera_.channel,
                                probe.value("enabled", false), checks, probe.value("matches", uint64_t{0}));
                    }
                }
                if (responseOk(probe) && probe.value("ready", false)) {
                    returnToLAN = true;
                    XV_INFO("Auto route: model={} lens={} LAN identity confirmed, returning to LAN",
                            camera_.model, camera_.channel.empty() ? "0" : camera_.channel);
                    break;
                }
            }
        }
        if (rawCaptureStopRequested_.exchange(false, std::memory_order_acq_rel)) {
            finishRawCapture(RawCaptureState::Interrupted, "Capture stopped by the user");
        }
        if (rawCapturePending &&
            std::chrono::steady_clock::now() >= rawCaptureDeadline) {
            finishRawCapture(RawCaptureState::Failed,
                             "No H.265 video packet arrived before the capture timed out");
        }
        if (meta.size == 0) {
            continue; // buffer was grown; the frame itself was dropped
        }

        {
            std::scoped_lock lock(statusMutex_);
            status_.framesReceived++;
            status_.bytesReceived += meta.size;
        }

        if (meta.kind == XMB_KIND_AUDIO) {
            // No unsolicited remote audio is decoded, recorded or played.
            if (!usingRelay || camera_.remoteAudio) {serviceAudio(buffer.data(), meta);bufferPacket(buffer.data(),meta);}
            continue;
        }
        if (meta.kind != XMB_KIND_VIDEO) {
            continue;
        }

        sawVideo = true;

        if (rawCapturePending) {
            const char* codec = meta.codec == XMB_CODEC_H265
                                    ? "H.265"
                                    : meta.codec == XMB_CODEC_H264 ? "H.264" : "Unknown";
            rawCaptureCodec = codec;
            if (std::chrono::steady_clock::now() >= rawCaptureDeadline) {
                finishRawCapture(RawCaptureState::Failed,
                                 "No H.265 video packet arrived before the capture timed out");
            } else if (meta.codec != XMB_CODEC_H265) {
                finishRawCapture(RawCaptureState::Failed,
                                 "The camera sent H.264; no H.265 capture file was written");
            } else {
                std::string error;
                if (!rawCapture.open(*rawCapturePath, error)) {
                    finishRawCapture(RawCaptureState::Failed, error);
                } else {
                    rawCapturePending = false;
                    rawCaptureActive = true;
                    rawCaptureClockStarted = true;
                    rawCaptureStartedAt = std::chrono::steady_clock::now();
                    publishRawCaptureStatus(RawCaptureState::Capturing,
                                            "Capturing H.265 video packets", rawCaptureCodec,
                                            rawCaptureAccessUnits, rawCaptureKeyframes,
                                            rawCapture.bytesWritten(), rawCaptureElapsedMs());
                }
            }
        }

        if (rawCaptureActive) {
            if (meta.codec != XMB_CODEC_H265) {
                finishRawCapture(RawCaptureState::Failed,
                                 "The video codec changed during the H.265 capture");
            } else if (std::chrono::steady_clock::now() - rawCaptureStartedAt >=
                       kRawCaptureDuration) {
                finishRawCapture(RawCaptureState::Complete, "10-second H.265 capture complete");
            } else if (meta.size > kRawCaptureMaxBytes - rawCapture.bytesWritten()) {
                finishRawCapture(RawCaptureState::Complete,
                                 "32 MiB H.265 capture limit reached");
            } else {
                std::string error;
                if (!rawCapture.write(buffer.data(), meta.size, error)) {
                    finishRawCapture(RawCaptureState::Failed, error);
                } else {
                    ++rawCaptureAccessUnits;
                    if (meta.keyframe != 0) {
                        ++rawCaptureKeyframes;
                    }
                    publishRawCaptureStatus(
                        RawCaptureState::Capturing, "Capturing H.265 video packets",
                        rawCaptureCodec, rawCaptureAccessUnits, rawCaptureKeyframes,
                        rawCapture.bytesWritten(), rawCaptureElapsedMs());
                    if (rawCapture.bytesWritten() >= kRawCaptureMaxBytes) {
                        finishRawCapture(RawCaptureState::Complete,
                                         "32 MiB H.265 capture limit reached");
                    } else if (std::chrono::steady_clock::now() - rawCaptureStartedAt >=
                               kRawCaptureDuration) {
                        finishRawCapture(RawCaptureState::Complete,
                                         "10-second H.265 capture complete");
                    }
                }
            }
        }

        if (rawCapturePending || rawCaptureActive) {
            continue;
        }

        if (!decoder.isOpen()) {
            std::string error;
            if (!decoder.open(gpu, meta.codec, error)) {
                XV_ERROR("{}: {}", camera_.label(), error);
                setStatus(StreamState::Failed, error);
                break;
            }
        }

        // Feeding inter frames before the first keyframe just produces decoder
        // noise, so wait for a clean entry point.
        if (!sawKeyframe) {
            if (meta.keyframe == 0) {
                continue;
            }
            sawKeyframe = true;
            setStatus(StreamState::Streaming, "Live");
            const char* codec = meta.codec == XMB_CODEC_H265 ? "H.265" : "H.264";
            {
                std::scoped_lock lock(statusMutex_);
                status_.codec = codec;
            }
            XV_INFO("{}: first keyframe, codec={}", camera_.label(),
                    codec);
        }

        // Recording takes the camera's bytes, not the decoder's picture, so it
        // happens before the decode and is unaffected by it.
        serviceGlobalRecording(buffer.data(), meta);
        serviceRecording(buffer.data(), meta);
        bufferPacket(buffer.data(),meta);

        decoder.decode(buffer.data(), meta.size, meta.pts_ms,
                       [this,&gpu](const AVFrame* frame) { motion_.sample(gpu,frame); onDecodedFrame(frame); });

        {
            const auto decoded = decoder.framesDecoded();
            if (decoded != previousDecoded) {
                if (previousDecoded == 0) {
                    const auto st = status();
                    XV_INFO("Live route: model={} lens={} mode={} route={} size={}x{}",
                            camera_.model, camera_.channel.empty() ? "0" : camera_.channel,
                            camera_.connection, usingRelay ? "CS2" : "LAN", st.width, st.height);
                }
                previousDecoded = decoded;
                lastDecodedActivity = std::chrono::steady_clock::now();
            }
            std::scoped_lock lock(statusMutex_);
            status_.framesDecoded = decoded;
        }
    }

    if (automatic && !usingRelay && !stopping_.load(std::memory_order_acquire)) {
        // Covers both a silent reader and a LAN stream which delivered bytes
        // but never produced a decoded picture. A transient healthy LAN drop
        // still gets one LAN-first retry via the ordinary Auto opener.
        preferRelay = autoVideoGap || previousDecoded == 0 ||
            std::chrono::steady_clock::now() - lastDecodedActivity >= kAutoVideoTimeout;
        if (preferRelay) XV_INFO("Auto route: model={} lens={} scheduling CS2 fallback",
                               camera_.model, camera_.channel.empty() ? "0" : camera_.channel);
    }
    if (returnToLAN) setStatus(StreamState::Reconnecting, "Local camera found; switching to LAN");

    if (rawCapturePending || rawCaptureActive) {
        if (rawCaptureStopRequested_.exchange(false, std::memory_order_acq_rel)) {
            finishRawCapture(RawCaptureState::Interrupted, "Capture stopped by the user");
        } else if (stopping_.load(std::memory_order_acquire)) {
            finishRawCapture(RawCaptureState::Interrupted,
                             "The stream stopped before the capture completed");
        } else {
            finishRawCapture(RawCaptureState::Interrupted,
                             "The stream ended before the capture completed");
        }
    }

    // Worth saying out loud: a camera that carried video but no audio after
    // being asked for both is the case where listening silently does nothing.
    if ((usingRelay ? camera_.remoteAudio : camera_.audio) && audioCodec_.load(std::memory_order_acquire) == 0 && sawVideo) {
        XV_WARN("{}: no audio arrived, although the session asked for it", camera_.label());
    }

    // Asked for before the handle closes, since closeStream invalidates it. This
    // is what used to make "session ended" indistinguishable from a camera that
    // simply went quiet: the bridge knew why the read failed, but nothing above
    // it ever asked.
    std::string endReason;
    if (!stopping_.load(std::memory_order_acquire)) {
        const Json stats = Bridge::instance().streamCommand(stream, Json{{"method", "stats"}});
        if (responseOk(stats)) {
            endReason = stats.value("error", std::string());
        }
    }

    // A file is finished with the session that filled it, so a reconnect starts
    // a new one rather than splicing two different sessions into one timeline.
    notifyGlobalSessionEnded();
    finishRecording();

    // Retire the handle before closing so a PTZ command in flight cannot follow
    // a pointer that is about to be freed.
    setCurrentStream(nullptr);
    Bridge::instance().closeStream(stream);

    if (!stopping_.load(std::memory_order_acquire)) {
        if (!endReason.empty()) {
            XV_INFO("{}: session ended: {}", camera_.label(), endReason);
        } else {
            XV_INFO("{}: session ended", camera_.label());
        }
    }

    return sawVideo;
}

void StreamWorker::onDecodedFrame(const AVFrame* frame) {
    bool dropped=false;
    {
        std::scoped_lock lock(frameMutex_);
        dropped=pendingFrame_ && pendingFrame_->data[0];
        if (dropped) av_frame_unref(pendingFrame_);
        else if (!pendingFrame_) pendingFrame_=av_frame_alloc();
        if (!pendingFrame_) return;
        if (av_frame_ref(pendingFrame_,frame)<0) {
            av_frame_free(&pendingFrame_);
            return;
        }
    }
    liveWake().signal();
    std::scoped_lock lock(statusMutex_);
    status_.width=frame->width;
    status_.height=frame->height;
    if (dropped) ++status_.dropped;
}

bool StreamWorker::present(D3D11Context& gpu, VideoFrameTexture& texture) {
    AVFrame* frame = nullptr;

    {
        std::scoped_lock lock(frameMutex_);
        if (!pendingFrame_ || !pendingFrame_->data[0]) return false;
        frame = pendingFrame_;
        pendingFrame_ = nullptr;
    }

    if (frame == nullptr) {
        return false;
    }

    const bool updated = texture.update(gpu, frame);
    // Recycle the AVFrame header only. Release the decoder surface immediately.
    av_frame_unref(frame);
    {
        std::scoped_lock lock(frameMutex_);
        if (!pendingFrame_) std::swap(pendingFrame_,frame);
    }
    av_frame_free(&frame);
    return updated;
}

void StreamWorker::setStatus(StreamState state, const std::string& message) {
    std::scoped_lock lock(statusMutex_);
    status_.state = state;
    status_.message = message;
}

StreamWorker::Status StreamWorker::status() const {
    std::scoped_lock lock(statusMutex_);
    return status_;
}

void StreamWorker::holdPtz(const std::string& direction) {
    if(!direction.empty())motion_.suppressPtz();
    if (status().protocol == "cs2-relay") return;
    {
        std::scoped_lock lock(ptzMutex_);
        ptzHeld_ = direction;
        ptzSingle_ = false;
        ptzGeneration_ = generation_.load();
        // Renewing the deadline is what keeps the stepping alive. A caller that
        // stops calling stops the movement, whether or not it says so.
        ptzHeldUntil_ = std::chrono::steady_clock::now() + kPtzHoldTimeout;
    }
    ptzSignal_.notify_one();
}

void StreamWorker::requestRemotePtzStep(const std::string& direction) {
    motion_.suppressPtz();
    const auto current = status();
    if (!supportsRemotePtz(camera_) || current.protocol != "cs2-relay" ||
        current.state != StreamState::Streaming ||
        (direction != "left" && direction != "right" && direction != "up" && direction != "down")) return;
    {
        std::scoped_lock lock(ptzMutex_);
        ptzHeld_ = direction;
        ptzSingle_ = true;
        ptzGeneration_ = generation_.load();
        ptzHeldUntil_ = std::chrono::steady_clock::now() + kPtzHoldTimeout;
    }
    ptzSignal_.notify_one();
}

void StreamWorker::releasePtz() {
    {
        std::scoped_lock lock(ptzMutex_);
        if (ptzHeld_.empty()) {
            return;
        }
        ptzHeld_.clear();
    }
    // Nothing is sent on release: the last step has already finished or will
    // finish on its own. The signal only wakes the loop out of its wait.
    ptzSignal_.notify_one();
}

void StreamWorker::setCurrentStream(Bridge::Stream stream) {
    // Taking the lock here also waits out any command already being sent, so a
    // handle is never closed while the PTZ thread is still inside the bridge.
    std::scoped_lock lock(streamMutex_);
    ++generation_;
    voiceUntil_=0;
    currentStream_ = stream;
}

void StreamWorker::ptzLoop() {
    // How often a held direction is repeated. One step is a few degrees, so this
    // sets the panning speed: short enough to feel continuous, long enough that a
    // brief tap nudges the lens instead of throwing it across the room.
    const auto kStepInterval = std::chrono::milliseconds(ptzRepeatMs(camera_.model));

    while (!stopping_.load(std::memory_order_acquire)) {
        std::string direction;
        bool single = false;
        unsigned requestGeneration = 0;

        {
            std::unique_lock lock(ptzMutex_);
            ptzSignal_.wait(lock, [this] {
                return !ptzHeld_.empty() || stopping_.load(std::memory_order_acquire);
            });

            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }

            // A hold nobody has renewed lately belongs to a pad that is no longer
            // on screen to release it.
            if (std::chrono::steady_clock::now() > ptzHeldUntil_) {
                ptzHeld_.clear();
                continue;
            }
            direction = ptzHeld_;
            single = ptzSingle_;
            requestGeneration = ptzGeneration_;
            // Consume a remote click exactly once. Never renew a hold over CS2.
            if (single) ptzHeld_.clear();
        }

        sendPtzStep(direction, single, requestGeneration);
        if (single) continue;

        // Sit out the interval, but give up the moment the button is released or
        // moves to another direction, so the pad stays responsive.
        std::unique_lock lock(ptzMutex_);
        ptzSignal_.wait_for(lock, kStepInterval, [this, &direction] {
            return ptzHeld_ != direction || stopping_.load(std::memory_order_acquire);
        });
    }
}

void StreamWorker::startRecording(std::filesystem::path directory) {
    startEventRecording(std::move(directory),0);
}
void StreamWorker::startEventRecording(std::filesystem::path directory,uint64_t event) {
    {
        std::scoped_lock lock(recordMutex_);
        recordDirectory_ = std::move(directory);
        requestedEvent_=event;requestedContinuousMinutes_=0;
    }
    {
        std::scoped_lock lock(statusMutex_);
        status_.recordingError.clear();
    }
    recordRequested_.store(true, std::memory_order_release);
}

void StreamWorker::startContinuousRecording(std::filesystem::path directory,int segmentMinutes){
    {
        std::scoped_lock lock(recordMutex_);
        recordDirectory_=std::move(directory);requestedEvent_=0;
        requestedContinuousMinutes_=nvr::minutes(segmentMinutes);
    }
    {std::scoped_lock lock(statusMutex_);status_.recordingError.clear();}
    recordRequested_.store(true,std::memory_order_release);
}
void StreamWorker::stopRecording() {
    // The reader thread owns the file and closes it when it next looks, which is
    // on the next frame. Doing it here would mean two threads in one muxer.
    recordRequested_.store(false, std::memory_order_release);
}

void StreamWorker::stopRawVideoCapture() {
    rawCaptureStopRequested_.store(true, std::memory_order_release);
}

void StreamWorker::attachGlobalRecorder(GlobalRecorder* recorder, std::string videoId,
                                        bool audioOwner) {
    std::scoped_lock lock(globalRecordMutex_);
    globalRecorder_ = recorder;
    globalVideoId_ = std::move(videoId);
    globalAudioOwner_ = audioOwner;
    if (globalRecorder_ != nullptr && globalAudioOwner_) {
        globalRecorder_->declareAudioFormat(
            camera_.did, audioCodec_.load(std::memory_order_acquire),
            audioRate_.load(std::memory_order_acquire));
    }
}

void StreamWorker::detachGlobalRecorder() {
    std::scoped_lock lock(globalRecordMutex_);
    globalRecorder_ = nullptr;
    globalVideoId_.clear();
    globalAudioOwner_ = false;
}

void StreamWorker::serviceAudio(const uint8_t* data, const XmbFrame& meta) {
    if (meta.codec != audioCodec_.load(std::memory_order_acquire) ||
        meta.sample_rate != audioRate_.load(std::memory_order_acquire)) {
        audioCodec_.store(meta.codec, std::memory_order_release);
        audioRate_.store(meta.sample_rate, std::memory_order_release);

        // Logged because until this line existed nobody knew what these
        // cameras actually send, and a model that sends something else is
        // going to be found by reading this.
        XV_INFO("{}: audio is {} at {} Hz, first packet {} bytes", camera_.label(),
                audio::codecName(meta.codec), meta.sample_rate, meta.size);

        {
            std::scoped_lock lock(statusMutex_);
            status_.audio =
                std::format("{} at {} kHz", audio::codecName(meta.codec), meta.sample_rate / 1000);
        }

        // A format that changed under a decoder that is already running is not
        // something the decoder can be told about, so it is reopened.
        audioDecoder_.close();
    }

    {
        std::scoped_lock lock(globalRecordMutex_);
        if (globalRecorder_ != nullptr && globalAudioOwner_) {
            globalRecorder_->submitAudio(camera_.did, data, meta.size, meta.codec, meta.sample_rate,
                                         meta.pts_ms);
        }
    }

    if (recorder_.recording() && !recordingRequested()) {
        finishRecording();
    }
    if (recorder_.recording() && recordingRequested()) {
        std::string error;
        if (!recorder_.writeAudio(data, meta.size, meta.pts_ms, error)) {
            abandonRecording(error);
        }
    }

    AudioPlayer* speaker = speaker_.load(std::memory_order_acquire);
    if (speaker == nullptr) {
        // Nobody is listening. Closing here rather than in mute() keeps the
        // decoder on the one thread that ever touches it.
        audioDecoder_.close();
        return;
    }

    if (!audioDecoder_.isOpen()) {
        std::string error;
        if (!audioDecoder_.open(meta.codec, meta.sample_rate, error)) {
            XV_WARN("{}: cannot listen: {}", camera_.label(), error);
            // Muting rather than retrying every packet: the next one would fail
            // the same way and fill the log doing it.
            mute();
            return;
        }
    }

    audioDecoder_.decode(data, meta.size,
                         [speaker](const AVFrame* frame) { speaker->submit(frame); });
}

void StreamWorker::listen(AudioPlayer* speaker) {
    speaker_.store(speaker, std::memory_order_release);
    std::scoped_lock lock(statusMutex_);
    status_.audible = speaker != nullptr;
}

void StreamWorker::mute() {
    listen(nullptr);
}

void StreamWorker::bufferPacket(const uint8_t* data,const XmbFrame& meta) {
    const int seconds=prerollSeconds_.load();
    if(seconds<=0){if(preroll_.bytes())preroll_.clear();return;}
    const bool video=meta.kind==XMB_KIND_VIDEO;
    int width=0,height=0;
    if(video){std::scoped_lock lock(statusMutex_);width=status_.width;height=status_.height;}
    preroll_.push(data,meta.size,video,video&&meta.keyframe!=0,meta.codec,meta.sample_rate,
                  width,height,meta.pts_ms,eventRecording::Clock::now(),seconds);
}
void StreamWorker::serviceRecording(const uint8_t* data, const XmbFrame& meta) {
    if (!recordRequested_.load(std::memory_order_acquire)) {
        finishRecording();
        return;
    }
    uint64_t event=0;int continuousMinutes=0;
    std::filesystem::path directory;
    {
        std::scoped_lock lock(recordMutex_);
        event=requestedEvent_;directory=recordDirectory_;continuousMinutes=requestedContinuousMinutes_;
    }
    if(recorder_.recording()&&(activeEvent_!=event||activeContinuousMinutes_!=continuousMinutes)){finishRecording();}
    const auto stampNow=std::chrono::system_clock::now();
    if(continuousMinutes&&(!recorder_.recording()||meta.keyframe))
        directory=nvr::hourDirectory(directory,stampNow);
    // Rotation only at a keyframe with codec parameter sets, no overlap.
    const int64_t limit=continuousMinutes?int64_t(continuousMinutes)*60000:recording::segmentLimitMs.load();
    if(recorder_.recording()&&meta.keyframe&&
        (recording::rotateDue(limit,recorder_.durationMs(),true)||
         (continuousMinutes&&recorder_.path().parent_path()!=directory))&&
        !videoParameterSets(data,meta.size,meta.codec).empty())finishRecording();
    if (!recorder_.recording()) {
        int width=0,height=0;
        {std::scoped_lock lock(statusMutex_);width=status_.width;height=status_.height;}
        const bool relay=status().protocol=="cs2-relay";
        const AudioTrack audio=relay&&!camera_.remoteAudio?AudioTrack{}:
            AudioTrack{audioCodec_.load(std::memory_order_acquire),audioRate_.load(std::memory_order_acquire),1};
        if(relay&&camera_.remoteAudio&&!audio.valid())return;
        const auto arrived=eventRecording::Clock::now();
        if(event&&bufferedEvent_!=event)preroll_.trim(arrived,prerollSeconds_.load());
        const auto& packets=preroll_.packets();
        const bool buffered=event&&bufferedEvent_!=event&&!packets.empty()&&
            packets.front().video&&packets.front().opening&&packets.front().codec==meta.codec&&
            packets.front().width==width&&packets.front().height==height;
        if(!buffered&&(meta.keyframe==0||width<=0||height<=0||
            videoParameterSets(data,meta.size,meta.codec).empty()))return;
        auto stamp=stampNow;
        if(buffered)stamp-=std::chrono::duration_cast<std::chrono::system_clock::duration>(arrived-packets.front().arrived);
        std::string name=recordingFileName(stamp);
        if(event)name="event-"+std::to_string(event)+"-"+name;
        if(continuousMinutes)name="continuous-"+name;
        const auto file=directory/std::filesystem::u8path(name);
        const auto* opening=buffered?packets.front().data.data():data;
        const auto openingSize=buffered?packets.front().data.size():meta.size;
        std::string error;
        if(!recorder_.open(file,stamp,meta.codec,width,height,opening,openingSize,audio,error)){
            XV_ERROR("{}: cannot record: {}",camera_.label(),error);
            recordRequested_.store(false,std::memory_order_release);
            std::scoped_lock lock(statusMutex_);status_.recordingError=error;return;
        }
        activeEvent_=event;activeContinuousMinutes_=continuousMinutes;if(event)bufferedEvent_=event;
        if(buffered){
            for(const auto& packet:packets){
                bool ok=true;
                if(packet.video)ok=recorder_.writeVideoAt(packet.data.data(),packet.data.size(),packet.pts,
                                                        packet.keyframe,packet.arrived,error);
                else if(audio.valid()&&packet.codec==audio.codec&&packet.rate==audio.sampleRate)
                    ok=recorder_.writeAudioAt(packet.data.data(),packet.data.size(),packet.pts,packet.arrived,error);
                if(!ok){abandonRecording(error);return;}
            }
        }
        if(relay)XV_INFO("CS2 recording started: model={} lens={} audio={}",camera_.model,
            camera_.channel.empty()?"0":camera_.channel,recorder_.hasAudio()?audio::codecName(audio.codec):"off");
    }
    std::string error;
    if (!recorder_.writeVideo(data,meta.size,meta.pts_ms,meta.keyframe!=0,error)) {
        abandonRecording(error);return;
    }
    publishRecordingStatus();
}
void StreamWorker::serviceGlobalRecording(const uint8_t* data, const XmbFrame& meta) {
    int width = 0;
    int height = 0;
    {
        std::scoped_lock lock(statusMutex_);
        width = status_.width;
        height = status_.height;
    }

    std::scoped_lock lock(globalRecordMutex_);
    if (globalRecorder_ != nullptr) {
        globalRecorder_->submitVideo(globalVideoId_, data, meta.size, meta.codec, width, height,
                                     meta.pts_ms, meta.keyframe != 0);
    }
}

void StreamWorker::notifyGlobalSessionEnded() {
    std::scoped_lock lock(globalRecordMutex_);
    if (globalRecorder_ != nullptr) {
        globalRecorder_->sessionEnded(globalVideoId_);
    }
}

void StreamWorker::abandonRecording(const std::string& error) {
    XV_ERROR("{}: recording stopped: {}", camera_.label(), error);

    // Dropping the request rather than retrying: whatever stopped the write,
    // the next packet would meet it again, and a file with a hole in the middle
    // is worth less than a short one that ends cleanly.
    recordRequested_.store(false, std::memory_order_release);
    {
        std::scoped_lock lock(statusMutex_);
        status_.recordingError = error;
    }
    finishRecording();
}

void StreamWorker::finishRecording() {
    if (!recorder_.recording()) {
        return;
    }

    const std::filesystem::path path = recorder_.path();
    const double megabytes = static_cast<double>(recorder_.bytesWritten()) / (1024.0 * 1024.0);
    const double seconds = static_cast<double>(recorder_.durationMs()) / 1000.0;

    if(status().protocol=="cs2-relay") XV_INFO("CS2 recording ended: model={} lens={} audio_track={} audio_written={}",
        camera_.model,camera_.channel.empty()?"0":camera_.channel,recorder_.hasAudio(),recorder_.wroteAudio());
    const auto duration=recorder_.durationMs();
    recorder_.close();
    if(activeEvent_&&duration>0)eventRecording::report({account_.userId,activeEvent_,path,duration});
    activeEvent_=0;activeContinuousMinutes_=0;
    XV_INFO("{}: recorded {:.1f} s, {:.1f} MB", camera_.label(), seconds, megabytes);

    publishRecordingStatus();
}

void StreamWorker::publishRecordingStatus() {
    std::scoped_lock lock(statusMutex_);
    status_.recording = recorder_.recording();
    status_.recordingPath = recorder_.recording() ? recorder_.path().filename().string() : "";
    status_.recordingFullPath=recorder_.recording()?recorder_.path():std::filesystem::path{};
    status_.recordedBytes = recorder_.bytesWritten();
    status_.recordedMs = recorder_.durationMs();
}

void StreamWorker::publishRawCaptureStatus(RawCaptureState state, const std::string& message,
                                           const std::string& codec, uint64_t accessUnits,
                                           uint64_t keyframes, uint64_t bytes, int elapsedMs) {
    std::scoped_lock lock(statusMutex_);
    status_.rawCaptureState = state;
    status_.rawCaptureMessage = message;
    status_.rawCaptureCodec = codec;
    status_.rawCaptureAccessUnits = accessUnits;
    status_.rawCaptureKeyframes = keyframes;
    status_.rawCaptureBytes = bytes;
    status_.rawCaptureElapsedMs = elapsedMs;
}

std::string StreamWorker::recordingFileName(
    std::chrono::system_clock::time_point recordingStartUtc) const {
    // Local time, because a recording is looked for by when it was made and the
    // person looking is in their own timezone. UTC if the zone database is not
    // there to ask, which is better than no file at all.
    std::string stamp;
    const auto now = std::chrono::floor<std::chrono::seconds>(recordingStartUtc);
    try {
        stamp = std::format("{:%Y-%m-%d %H-%M-%S}",
                            std::chrono::zoned_time{std::chrono::current_zone(), now});
    } catch (const std::exception&) {
        stamp = std::format("{:%Y-%m-%d %H-%M-%S}", now);
    }

    // Everything Windows will not have in a name, plus the separators, so a
    // camera called "Front / Back" cannot write into a directory of its own.
    std::string name = camera_.label();
    for (char& c : name) {
        if (static_cast<unsigned char>(c) < 0x20 ||
            std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) {
            c = '-';
        }
    }

    static std::atomic<uint64_t> serial{0};
    return std::format("{} {} - {}-{}.mkv", name, stamp, GetCurrentProcessId(), ++serial);
}

void StreamWorker::talkButton(bool pressed, bool held) {
    if(!held) { voiceUntil_=0; return; }
    if(!pressed) {
        auto last=voiceUntil_.load();
        const auto now=GetTickCount64();
        if(last>now) voiceUntil_.compare_exchange_strong(last,now+180);
        return;
    }
    if(stopping_ || voiceState_>0 || !voice::pressed()) return;
    const auto current = status();
    if (current.protocol == "cs2-relay" &&
        (!supportsRemoteTalk(camera_) || current.state != StreamState::Streaming ||
         current.audio.empty() || current.audible)) return;
    if(voiceThread_.joinable()) voiceThread_.join();
    voiceState_=1;
    voiceUntil_=GetTickCount64()+180;
    try { voiceThread_=std::thread(&StreamWorker::talkLoop,this); }
    catch(...) {voiceState_=-1;}
}

void StreamWorker::talkLoop() {
    static std::mutex oneMicrophone;
    std::unique_lock exclusive(oneMicrophone,std::try_to_lock);
    if(!exclusive) {voiceState_=-1;return;}
    const unsigned session=generation_.load();
    const bool remote = status().protocol == "cs2-relay";
    const bool cw100 = camera_.model == "chuangmi.camera.075ae1";
    const bool cw100Opus = cw100 && audioCodec_.load() == 4;
    std::string speakerReply = "not-available";
    uint64_t sentFrames = 0;
    const auto limit=GetTickCount64()+30000;
    bool cancelled=false;
    auto active=[&] {
        auto now=GetTickCount64();
        if(stopping_ || generation_!=session || now>=voiceUntil_ || now>=limit || !voice::pressed()) cancelled=true;
        return !cancelled;
    };
    auto send=[&](const Json& request,bool finish=false) {
        std::scoped_lock lock(streamMutex_);
        if(!currentStream_ || generation_!=session || (!finish && !active())) return false;
        const auto response=Bridge::instance().streamCommand(currentStream_,request);
        if(cw100 && finish && responseOk(response))
            speakerReply=response.value("speaker_reply",std::string("not-available"));
        return responseOk(response);
    };
    bool started=false;
    int result=0;
    try {
        voice::Encoder encoder;
        voice::Mic mic;
        if(active() && !encoder.open(audioCodec_,audioRate_,cw100Opus?40:20)) result=-2;
        if(!result && active() && !mic.open(encoder.rate,encoder.samples)) result=-1;
        if(!result && active() && mic.device) {
            started=true;
            if(!send(Json{{"method","talk.start"}})) result=active()?-3:0;
            if(!result && cw100 && active()) {
                // Some camera firmware needs time to open its physical speaker.
                // Do not start the microphone during this cancellable wait.
                const auto readyAt=GetTickCount64()+1000;
                while(active() && GetTickCount64()<readyAt) Sleep(10);
            }
            if(!result && active() && waveInStart(mic.device)) result=-1;
            else if(!result && active()) {
                voiceState_=2;
                if (remote) XV_INFO("Remote talk: model={} lens=0 started", camera_.model);
                int index=0;
                auto last=GetTickCount64();
                while(active()) {
                    WAVEHDR& h=mic.buffers[index];
                    if(!(h.dwFlags&WHDR_DONE)) {
                        if(GetTickCount64()-last>1000) {result=-1;break;}
                        Sleep(3);
                        continue;
                    }
                    last=GetTickCount64();
                    if(h.dwBytesRecorded!=h.dwBufferLength) {result=-1;break;}
                    auto data=encoder.encode(h.lpData);
                    if(data.empty()) {result=-2;break;}
                    if(!send(Json{{"method","talk.frame"},{"voice",data},{"cmd",encoder.wire}})) {
                        result=active()?-3:0;
                        break;
                    }
                    ++sentFrames;
                    if(waveInAddBuffer(mic.device,&h,sizeof(h))) {result=-1;break;}
                    index=(index+1)%4;
                }
            }
        }
    } catch(...) {result=-3;}
    if(started) {
        try { if(!send(Json{{"method","talk.stop"}},true) && generation_==session) result=-3; }
        catch(...) {result=-3;}
    }
    if (remote) XV_INFO("Remote talk: model={} lens=0 ended frames={} result={}", camera_.model, sentFrames, result);
    if(cw100) XV_INFO("CW100 voice: route={} duration_ms={} frames={} result={} reply={}",
        remote?"CS2":"LAN",cw100Opus?40:20,sentFrames,result,speakerReply);
    if(result) XV_WARN("Push-to-talk ended with error {}",result);
    voiceUntil_=0;
    voiceState_=result;
}

void StreamWorker::sendPtzStep(const std::string& direction, bool remoteOnly, unsigned generation) {
    // Holding the stream lock for the send also keeps the handle alive for its
    // duration, which is why the session retires the handle under the same lock.
    std::scoped_lock lock(streamMutex_);
    if (currentStream_ == nullptr || generation_.load() != generation) {
        return; // between sessions; never send a queued press to a new handle
    }
    const auto current = status();
    if ((current.protocol == "cs2-relay") != remoteOnly ||
        (remoteOnly && (!supportsRemotePtz(camera_) || current.state != StreamState::Streaming))) return;

    const Json response = Bridge::instance().streamCommand(
        currentStream_, Json{{"method", "ptz.step"}, {"direction", direction}});

    if (!responseOk(response)) {
        XV_WARN("{}: pan/tilt step {} failed: {}", camera_.label(), direction,
                responseError(response));
        return;
    }

    if (remoteOnly) XV_INFO("Remote PTZ: model={} lens=0 direction={} sent", camera_.model, direction);
    else XV_DEBUG("{}: pan/tilt step {}", camera_.label(), direction);
}

} // namespace xv
