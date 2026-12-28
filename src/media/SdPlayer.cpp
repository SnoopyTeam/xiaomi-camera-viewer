#include "media/SdPlayer.h"
#include "media/SdPrefetch.h"
#include "media/SdIndex.h"
#include "media/DualSync.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <format>
#include <iterator>
#include <string_view>
#include <system_error>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
}

#include "app/Log.h"

namespace xv {

namespace {

// A frame timestamp that runs backwards by more than this means the camera has
// moved to another recording rather than that frames arrived out of order.
// Clips are about a minute, so a second is far below any real boundary and far
// above any jitter.
constexpr int64_t kResetThresholdMs = 1000;

// Playback on a two-lens camera's main lens arrives as the primary picture.
// The second tile still opens that same session so RDT can fetch its files;
// live frames on that socket are the other lens and are not shown.
std::string playbackChannel(const CameraConfig& camera) {
    if (offersSecondLiveLens(camera.model)) {
        return {};
    }
    return camera.channel;
}

// Which channel the camera indexes and files this tile's recordings under.
//
// The live channel and the storage channel are different numbering: a CW500's
// second lens streams as channel 1 and records to channel 10. Getting this
// wrong is quiet rather than loud -- an unrecorded channel has an empty index,
// so the card looks empty instead of misaddressed.
uint32_t recordingFileChannel(const CameraConfig& camera) {
    return sdRecordingChannel(camera.model, camera.channel);
}

std::string utf8Of(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::filesystem::path pathFromUtf8(const std::string& text) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::string safeFileStem(const std::string& label) {
    std::string name = label;
    for (char& c : name) {
        if (static_cast<unsigned char>(c) < 0x20 ||
            std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) {
            c = '-';
        }
    }
    return name;
}

std::string clipStamp(int64_t epoch) {
    const auto instant = std::chrono::sys_seconds{std::chrono::seconds{epoch}};
    try {
        return std::format("{:%Y-%m-%d %H-%M-%S}",
                           std::chrono::zoned_time{std::chrono::current_zone(), instant});
    } catch (const std::exception&) {
        return std::format("{:%Y-%m-%d %H-%M-%S}", instant);
    }
}

std::filesystem::path uniqueDestination(std::filesystem::path path) {
    if (!std::filesystem::exists(path)) {
        return path;
    }
    const auto parent = path.parent_path();
    const auto stem = path.stem();
    const auto ext = path.extension();
    for (int n = 2; n < 1000; ++n) {
        auto candidate = parent / stem;
        candidate += std::format(" ({})", n);
        candidate += ext;
        if (!std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return path;
}

// The camera's local date of an instant, as the event index names its days.
std::string localDayStamp(int64_t epoch) {
    const auto instant = std::chrono::sys_seconds{std::chrono::seconds{epoch}};
    try {
        return std::format("{:%Y%m%d}",
                           std::chrono::zoned_time{std::chrono::current_zone(), instant});
    } catch (const std::exception&) {
        return std::format("{:%Y%m%d}", instant);
    }
}

// Which detection a clip is labelled with when it holds several, as Mi Home's
// timeline ranks them: a person over a changed picture, a face over a person.
int sdKindPriority(int32_t kind) {
    switch (kind) {
    case kSdKindNone: return -1;
    case kSdKindPlain: return 0;
    case kSdKindMotion: return 1;
    case kSdKindAbnormalSound:
    case kSdKindLoudSound: return 2;
    case kSdKindPerson: return 3;
    case kSdKindCat:
    case kSdKindDog: return 7;
    case kSdKindFace: return 8;
    case kSdKindKnownFace: return 9;
    case kSdKindBabyCry: return 14;
    case kSdKindCalling: return 50;
    default: return 5;
    }
}

std::string avError(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, text, sizeof(text));
    return text;
}

} // namespace

SdPlayer::~SdPlayer() {
    close();
}

void SdPlayer::open(D3D11Context& gpu, CameraConfig camera, AccountConfig account) {
    close();

    filePaused_ = false;
    continuous_ = true;
    peerOffsetMs_ = 0;
    saveBusy_ = false;
    otherFailed_ = false;
    dualEnabled_ = true;
    otherLoading_ = false;
    indexTried_ = false;
    camera_ = std::move(camera);
    if (remoteSecondarySD()) continuous_ = false;
    if (remoteSD()) dualEnabled_ = false;
    storageChannel_ = recordingFileChannel(camera_);
    account_ = std::move(account);
    gpu_ = &gpu;

    stopping_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    speed_.store(1, std::memory_order_release);
    filePlaying_.store(false, std::memory_order_release);
    fileAbort_.store(false, std::memory_order_release);
    fileBusy_.store(false, std::memory_order_release);

    {
        std::scoped_lock lock(clipsMutex_);
        clips_.clear();
        // Invalidate the previous camera's browser even if this open fails.
        catalogueVersion_.fetch_add(1, std::memory_order_acq_rel);
    }
    {
        std::scoped_lock lock(commandMutex_);
        catalogueWanted_ = true;
        playWanted_ = 0;
        pauseWanted_ = false;
        lensProbeWanted_ = false;
        eventDays_.clear();
    }

    // A previous camera's error, position and picture size would otherwise
    // describe this one until it produced its own.
    {
        std::scoped_lock lock(statusMutex_);
        status_ = Status{};
        status_.filePlayback = usesFilePlayback();
    }
    currentClip_ = 0;
    lastPts_ = -1;
    awaitingFirstFrame_.store(false, std::memory_order_release);
    playingFrom_.store(0, std::memory_order_release);
    invalidatePicture();

    setState(SdState::Connecting, "Connecting to the camera");

    thread_ = std::thread(&SdPlayer::run, this, &gpu);
    commandThread_ = std::thread(&SdPlayer::commandLoop, this);
    saveThread_ = std::thread(&SdPlayer::saveLoop, this);
    if (usesFilePlayback()) {
        fileThread_ = std::thread(&SdPlayer::fileLoop, this);
    }
}

void SdPlayer::close() {
    if (!running_.load(std::memory_order_acquire) && !thread_.joinable()) {
        return;
    }

    stopping_.store(true, std::memory_order_release);
    fileAbort_.store(true, std::memory_order_release);
    commandSignal_.notify_all();
    fileSignal_.notify_all();
    saveSignal_.notify_all();

    // The reader is blocked in readFrame. Closing the session is what unblocks
    // it; joining first waits for a camera that has gone silent, which is
    // exactly the state playback-stop can leave behind. FetchRecording waits
    // on the same session, so this unblocks a download in flight too.
    closeSession();

    if (thread_.joinable()) {
        thread_.join();
    }
    if (commandThread_.joinable()) {
        commandThread_.join();
    }
    if (fileThread_.joinable()) {
        fileThread_.join();
    }
    if (saveThread_.joinable()) {
        saveThread_.join();
    }

    clearFileQueue();
    {
        std::scoped_lock lock(saveMutex_);
        saveQueue_.clear();
        saveDirectory_.clear();
    }
    cachedOther_.reset();
    otherIndex_.clear();
    otherTexture_.reset();
    av_frame_free(&pendingOther_);
    fileAudioDecoder_.close();
    gpu_ = nullptr;

    running_.store(false, std::memory_order_release);

    std::scoped_lock lock(frameMutex_);
    if (pendingFrame_ != nullptr) {
        av_frame_free(&pendingFrame_);
    }
}

void SdPlayer::run(D3D11Context* gpu) {
    if (!openSession(remoteSecondarySD())) {
        running_.store(false, std::memory_order_release);
        commandSignal_.notify_all();
        return;
    }

    setState(SdState::Loading, "Reading the card's catalogue");
    commandSignal_.notify_all();

    VideoDecoder decoder,peerDecoder;
    int64_t generation=0;
    std::vector<uint8_t> buffer;
    XmbFrame meta{};

    // Sessions that die soon after opening, in a row. A camera on weak Wi-Fi
    // drops a session now and then and takes the next one happily; one that
    // keeps dropping them straight away is not coming back.
    int quickFailures = 0;
    auto openedAt = std::chrono::steady_clock::now();

    while (!stopping_.load(std::memory_order_acquire)) {
        if (Bridge::instance().readFrame(stream(), buffer, meta)) {
            // fall through to handle the frame
        } else if (stopping_.load(std::memory_order_acquire)) {
            break;
        } else {
            const std::string reason = sessionEndReason();
            XV_WARN("{}: playback session ended: {}", camera_.label(),
                    reason.empty() ? std::string("no reason given") : reason);

            const bool quick = std::chrono::steady_clock::now() - openedAt < std::chrono::seconds(15);
            quickFailures = quick ? quickFailures + 1 : 0;
            if (quickFailures >= 3 || !reconnect()) {
                setError(reason.empty() ? std::string("The camera ended the session")
                                        : "The camera ended the session: " + reason);
                break;
            }
            openedAt = std::chrono::steady_clock::now();
            decoder.flush();
            continue;
        }
        if (meta.size == 0) {
            continue; // the buffer was grown; this frame itself was dropped
        }

        // On the second CW500 lens the live frames on this socket are the
        // primary picture. Skip them: that is not this tile's playback, which
        // arrives as downloaded files instead.
        if (usesFilePlayback()) {
            continue;
        }

        if (meta.kind == XMB_KIND_AUDIO) {
            serviceAudio(buffer.data(), meta);
            continue;
        }
        if (meta.kind != XMB_KIND_VIDEO && !(nativeDual() && meta.kind==3)) continue;
        if(nativeDual() && ((meta.kind==3)!=(recordingFileChannel(camera_)==10))){
            const auto epoch=playAnsweredMs_.load();
            if(!paired() || !epoch || !playingFrom_.load() || otherFailed_.load()) continue;
            if(generation!=epoch){
                peerDecoder.close();
                generation=epoch;
            }
            if(!peerDecoder.isOpen()){
                if(!meta.keyframe) continue;
                std::string err;
                if(!peerDecoder.open(*gpu,meta.codec,err)){otherFailed_=true;continue;}
            }
            peerDecoder.decode(buffer.data(),meta.size,meta.pts_ms,[this,epoch](const AVFrame* frame){
                std::scoped_lock lock(frameMutex_);
                if(!paired() || epoch!=playAnsweredMs_.load() || !playingFrom_.load() || awaitingFirstFrame_.load()) return;
                av_frame_free(&pendingOther_);
                pendingOther_=av_frame_clone(frame);
                clearOther_=false;
            });
            continue;
        }

        onFrame(buffer.data(), meta, decoder, *gpu);
    }

    // close() may already have taken the handle to unblock this loop.
    closeSession();
    running_.store(false, std::memory_order_release);
    commandSignal_.notify_all();
}

std::string SdPlayer::sessionEndReason() {
    const Bridge::Stream current = stream();
    if (current == nullptr) {
        return {};
    }
    const Json stats = Bridge::instance().streamCommand(current, Json{{"method", "stats"}});
    return responseOk(stats) ? stats.value("error", std::string()) : std::string();
}

bool SdPlayer::reconnect() {
    // Where the picture was, so the new session can carry on from there.
    SdState was = SdState::Idle;
    int64_t at = 0;
    {
        std::scoped_lock lock(statusMutex_);
        was = status_.state;
        at = status_.position > 0 ? status_.position : status_.requested;
    }

    closeSession();

    constexpr int kAttempts = 4;
    bool opened = false;
    for (int attempt = 0; attempt < kAttempts && !opened; ++attempt) {
        setState(SdState::Connecting, "Reconnecting to the camera");
        // A camera that has just dropped a session ignores discovery for a
        // few seconds, so the first try waits too.
        const auto wait = std::chrono::seconds(1 << attempt);
        const auto until = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < until) {
            if (stopping_.load(std::memory_order_acquire)) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        opened = openSession();
    }
    if (!opened) {
        return false;
    }

    // A new session starts on the live picture, with its own clock.
    lastPts_ = -1;
    playAnsweredMs_.store(0, std::memory_order_release);
    {
        std::scoped_lock lock(statusMutex_);
        status_.error.clear();
    }

    if (clipCount() == 0) {
        {
            std::scoped_lock lock(commandMutex_);
            catalogueWanted_ = true;
        }
        setState(SdState::Loading, "Reading the card's catalogue");
    } else if ((was == SdState::Playing || was == SdState::Failed) && at > 0) {
        XV_INFO("{}: reconnected, carrying on from {}", camera_.label(), at);
        requestPlay(at, true);
    } else if (was == SdState::Paused && at > 0) {
        // Paused stays paused: stop the live picture this session started
        // with, and keep the held one on screen until Continue.
        XV_INFO("{}: reconnected, still paused at {}", camera_.label(), at);
        awaitingFirstFrame_.store(true, std::memory_order_release);
        if (usesFilePlayback()) {
            filePaused_ = true;
            setState(SdState::Paused, "Paused");
        } else {
            std::scoped_lock lock(commandMutex_);
            pauseWanted_ = true;
        }
    } else {
        awaitingFirstFrame_.store(false, std::memory_order_release);
        playingFrom_.store(0, std::memory_order_release);
        setState(SdState::Ready, usesFilePlayback() ? "Pick a clip" : "Live");
    }
    commandSignal_.notify_all();
    return true;
}

bool SdPlayer::openSession(bool retryGreeting) {
    Json request{
        {"user_id", account_.userId},
        {"did", camera_.did},
        {"model", camera_.model},
        {"ip", camera_.ip},
        {"channel", playbackChannel(camera_)}, {"native_sd",nativeDual()},
        {"quality", camera_.quality},
        // TCP, not because it is faster but because the catalogue is rebuilt
        // from a byte stream spanning hundreds of transport messages and UDP
        // reorders them. The result of getting this wrong is not a slower read
        // but a meaningless one, which reads as a camera with an empty card.
        // A camera that only offers UDP is left to choose; the bridge puts its
        // RDT channel back in order instead.
        {"transport", playbackOptions().transport},
        {"audio", true},
    };

    if (remoteSD()) {
        request["remote_sd"] = true;
        request["connection"] = "online";
        request["channel"] = remoteSecondarySD() ? "1" : "0";
        request["native_sd"] = false;
        request["audio"] = false;
        request["remote_audio"] = false;
        request.erase("ip");
        request.erase("transport");
    }
    XV_INFO("{}: opening for SD playback via {}", camera_.label(), remoteSD() ? "CS2" : "LAN");

    Json info;
    Bridge::Stream stream = nullptr;
    const int attempts = retryGreeting && remoteSecondarySD() ? 3 : 1;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (stopping_.load(std::memory_order_acquire)) return false;
        if (attempt > 0) {
            setState(SdState::Connecting, std::format("CS2: retry {} / {}", attempt + 1, attempts));
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2 * attempt);
            while (std::chrono::steady_clock::now() < until) {
                if (stopping_.load(std::memory_order_acquire)) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        info = Json{};
        stream = Bridge::instance().openStream(request, info);
        if (stream != nullptr) break;
        const std::string reason = responseError(info);
        XV_WARN("{}: could not open for playback: {} (attempt {}/{})", camera_.label(), reason,
                attempt + 1, attempts);
        if (attempt + 1 == attempts || !reason.starts_with("CS2-04")) {
            setError(reason);
            return false;
        }
    }

    if (remoteSD() && (info.value("protocol", std::string{}) != "cs2-relay" ||
                       !info.value("remote_sd", false) ||
                       info.value("storage_channel", 0) != (remoteSecondarySD() ? 10 : 0) ||
                       info.value("media_channel", std::string{}) != (remoteSecondarySD() ? "1" : "0"))) {
        Bridge::instance().closeStream(stream);
        setError("CS2 SD: relay-only storage session unavailable");
        return false;
    }
    XV_INFO("{}: playback session over {}", camera_.label(),
            info.value("protocol", std::string("?")));
    if (remoteSD()) XV_INFO("CS2 SD: media channel {}, storage channel {}",
                            info.value("media_channel", std::string("?")), info.value("storage_channel", 0));

    std::unique_lock lock(streamMutex_);
    if (stopping_.load(std::memory_order_acquire)) {
        lock.unlock();
        Bridge::instance().closeStream(stream);
        return false;
    }
    stream_ = stream;
    return true;
}

void SdPlayer::closeSession() {
    Bridge::Stream stream = nullptr;
    {
        std::scoped_lock lock(streamMutex_);
        stream = stream_;
        stream_ = nullptr;
    }
    if (stream != nullptr) {
        Bridge::instance().closeStream(stream);
    }
}

Bridge::Stream SdPlayer::stream() const {
    std::scoped_lock lock(streamMutex_);
    return stream_;
}

void SdPlayer::commandLoop() {
    while (!stopping_.load(std::memory_order_acquire)) {
        bool wantCatalogue = false;
        int64_t wantPlay = 0;
        bool wantPause = false;
        bool wantLensProbe = false;
        std::string eventDay;

        {
            std::unique_lock lock(commandMutex_);
            commandSignal_.wait(lock, [this] {
                return stopping_.load(std::memory_order_acquire) ||
                       !running_.load(std::memory_order_acquire) ||
                       ((catalogueWanted_ || playWanted_ != 0 || pauseWanted_ || lensProbeWanted_ ||
                         !eventDays_.empty()) &&
                        stream() != nullptr);
            });

            if (stopping_.load(std::memory_order_acquire) ||
                !running_.load(std::memory_order_acquire)) {
                return;
            }

            wantCatalogue = catalogueWanted_;
            catalogueWanted_ = false;
            wantPlay = playWanted_;
            playWanted_ = 0;
            wantPause = pauseWanted_;
            pauseWanted_ = false;
            if (!wantCatalogue && wantPlay == 0 && !wantPause && lensProbeWanted_) {
                wantLensProbe = true;
                lensProbeWanted_ = false;
            }
            // One day of the event index per pass, and only when nothing the
            // user asked for is waiting: a play request goes first.
            if (!wantCatalogue && wantPlay == 0 && !wantPause && !wantLensProbe && !eventDays_.empty()) {
                eventDay = eventDays_.front();
                eventDays_.pop_front();
            }
        }

        if (wantCatalogue) {
            loadCatalogue();
        }
        if (wantLensProbe) {
            runLensProbe();
            continue;
        }
        if (!eventDay.empty()) {
            loadEventDay(eventDay);
            continue;
        }

        // A play asked for after the pause supersedes it.
        if (wantPause && wantPlay == 0) {
            if (usesFilePlayback()) {
                filePaused_ = true;
                setState(SdState::Paused, "Paused");
                continue;
            }
            const Json answer =
                Bridge::instance().streamCommand(stream(), {{"method", "playback.pause"}});
            if (!responseOk(answer)) {
                XV_WARN("{}: could not pause playback: {}", camera_.label(),
                        responseError(answer));
                setError(responseError(answer));
            } else {
                setState(SdState::Paused, "Paused");
            }
            continue;
        }
        if (wantPlay == 0) {
            continue;
        }

        // Stopping is asked for with a negative instant, since zero already
        // means "nothing pending".
        if (wantPlay < 0) {
            awaitingFirstFrame_.store(false, std::memory_order_release);
            if (usesFilePlayback()) {
                abortFilePlayback();
                filePlaying_.store(false, std::memory_order_release);
                invalidatePicture();
            } else {
                const Json answer = Bridge::instance().streamCommand(
                    stream(), {
                                  {"method", "playback.stop"},
                                  {"resume_live", playbackOptions().resumeLiveOnStop},
                              });
                if (!responseOk(answer)) {
                    XV_WARN("{}: could not stop playback: {}", camera_.label(),
                            responseError(answer));
                }
            }
            playingFrom_.store(0, std::memory_order_release);
            {
                std::scoped_lock lock(statusMutex_);
                status_.position = 0;
                status_.requested = 0;
            }
            setState(SdState::Ready, usesFilePlayback() ? "Pick a clip" : "Live");
            continue;
        }

        if (usesFilePlayback()) {
            runFilePlayback(wantPlay);
            continue;
        }

        // A clip's own start is the only thing the camera accepts, so the
        // instant asked for is translated into the clip covering it here rather
        // than in the UI, which should not have to know that.
        SdClip clip;
        size_t index = 0;
        {
            std::scoped_lock lock(clipsMutex_);
            const auto after = std::upper_bound(
                clips_.begin(), clips_.end(), wantPlay,
                [](int64_t instant, const SdClip& c) { return instant < c.start; });
            if (after == clips_.begin()) {
                setError("The card holds nothing that far back");
                continue;
            }
            auto found = std::prev(after);
            // A moment in a gap between recordings (the camera was off, or
            // the card was out) starts what came next rather than the tail of
            // what came before it.
            if (wantPlay >= found->end() && after != clips_.end() &&
                playbackOptions().seeksInClip) {
                found = after;
            }
            clip = *found;
            index = static_cast<size_t>(std::distance(clips_.begin(), found));
        }

        setState(SdState::Playing, "Asking the camera for the recording");

        // Far enough ahead that the camera runs on into the clips that follow
        // rather than stopping at the end of this one. It restarts its
        // timestamps at each boundary, which is what trackPosition counts.
        constexpr int64_t kRunOnSeconds = 6 * 60 * 60;

        const SdPlaybackQuirks quirks = playbackOptions();

        // Where in the clip to begin. The camera seeks to the keyframe before
        // it and keeps counting timestamps from the clip's own start, so the
        // position on screen needs no correction. The last seconds of a clip
        // are stepped back from, as Mi Home does: a seek that lands on the
        // final GOP would end the clip before the picture appeared.
        int64_t offset = 0;
        if (quirks.seeksInClip) {
            offset = std::clamp<int64_t>(wantPlay - clip.start, 0,
                                         std::max<int64_t>(clip.duration - 1, 0));
            if (!nativeDual() && clip.duration > 5 && offset >= clip.duration - 2) {
                offset -= 5;
            }
        }

        playAnsweredMs_.store(0, std::memory_order_release);
        Json request{
            {"method", "playback.start"},
            {"start", clip.start},
            {"end", clip.start + kRunOnSeconds},
        };
        if (offset > 0) {
            request["offset"] = offset;
        }
        if (!quirks.autoSwitchToLive) {
            request["autoswitchtolive"] = false;
        }
        const int speed = quirks.fastSpeeds ? speed_.load(std::memory_order_acquire) : 1;
        if (speed > 1 || nativeDual()) request["speed"] = speed;
        if(nativeDual()){
            const auto channel=fileChannel();
            const auto at=clip.start+offset;
            Json entries=Json::array({Json{{"channel",channel},{"start",clip.start},{"offset",offset}}});
            otherFailed_=false;
            if(paired()){
                const unsigned peer=channel==0?10:0;
                if(!indexTried_){
                    auto r=Bridge::instance().streamCommand(stream(),{{"method","recordings.other"},{"channel",peer}});
                    if(stopping_ || commandInterrupted()) continue;
                    if(responseOk(r) && r.contains("clips") && r["clips"].is_array()){
                        otherIndex_.clear();
                        for(const auto& e:r["clips"]) if(e.is_object())
                            otherIndex_.push_back({e.value("start",int64_t{}),e.value("duration",int32_t{})});
                        indexTried_=true;
                    }
                }
                for(const auto& c:otherIndex_) if(c.start>0 && c.start<=at && at<c.start+c.duration){
                    Json entry={{"channel",peer},{"start",c.start},{"offset",at-c.start}};
                    if(peer==0) entries.insert(entries.begin(),entry);
                    else entries.push_back(entry);
                    break;
                }
                otherFailed_=entries.size()!=2;
            }
            request["entries"]=entries;
            std::scoped_lock lock(frameMutex_);
            av_frame_free(&pendingOther_);
            clearOther_=true;
        }

        const Json answer = Bridge::instance().streamCommand(stream(), request);

        if (!responseOk(answer)) {
            awaitingFirstFrame_.store(false, std::memory_order_release);
            setError(responseError(answer));
            continue;
        }
        if (!answer.value("found", false)) {
            awaitingFirstFrame_.store(false, std::memory_order_release);
            // The camera listed this clip and now cannot open it, which happens
            // when the card has wrapped since the catalogue was read.
            setError("The camera no longer has that recording");
            continue;
        }

        currentClip_ = index;
        playingFrom_.store(clip.start, std::memory_order_release);
        playAnsweredMs_.store(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count(),
            std::memory_order_release);

        {
            std::scoped_lock lock(statusMutex_);
            status_.requested = clip.start + offset;
        }
        setState(SdState::Playing, "Playing");

        XV_INFO("{}: playing from {} +{}s ({}s) at {}x", camera_.label(), clip.start, offset,
                clip.duration, speed);
    }
}

void SdPlayer::loadCatalogue() {
    const auto started = std::chrono::steady_clock::now();

    // Each lens keeps its own catalogue, and their clip boundaries do not line
    // up: on a CW500 only about 1,300 of some 20,500 starts are shared. So this
    // has to be the tile's own channel, not channel 0 with the starts reused.
    const auto list = [this](uint32_t channel) {
        Json response = Bridge::instance().streamCommand(
            stream(), {{"method", "recordings.list"}, {"channel", channel}});
        XV_INFO("{}: SD index channel={} ok={} clips={}", camera_.label(), channel,
                responseOk(response), response.contains("clips") ? response["clips"].size() : 0);
        return response;
    };
    const bool secondary = experimentalDualSd(camera_.model) && recordingFileChannel(camera_) == 10;
    uint32_t selected = recordingFileChannel(camera_);
    Json answer = list(selected);
    const auto emptyIndex = [&answer]() {
        return emptySdIndex(responseOk(answer), answer.contains("clips") && !answer["clips"].empty(),
                            responseOk(answer) ? std::string{} : responseError(answer));
    };
    if (secondary && !remoteSD() && !nativeDual() && emptyIndex() && !stopping_.load()) {
        selected = 1;
        answer = list(selected);
        if (emptyIndex()) {
            setError("No clips found for lens 2 (SD channels 10 and 1). Check lens 1.");
            return;
        }
    }

    if (!responseOk(answer)) {
        setError(responseError(answer));
        return;
    }

    std::vector<SdClip> clips;
    for (const auto& entry : answer.value("clips", Json::array())) {
        clips.push_back(SdClip{
            entry.value("start", int64_t{0}),
            entry.value("duration", int32_t{0}),
            entry.value("event", false),
        });
    }

    if (clips.empty()) {
        setError(secondary ? "No clips found for lens 2 (SD channels 10 and 1). Check lens 1."
                           : "The camera has no recordings, or no card");
        return;
    }

    storageChannel_ = selected;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    XV_INFO("{}: {} clips on the card, read in {}ms", camera_.label(), clips.size(),
            elapsed.count());

    const int64_t oldest = clips.front().start;
    const int64_t newest = clips.back().end();

    size_t count = 0;
    {
        std::scoped_lock lock(clipsMutex_);
        clips_ = std::move(clips);
        count = clips_.size();
    }
    catalogueVersion_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::scoped_lock lock(statusMutex_);
        status_.clips = count;
        status_.oldest = oldest;
        status_.newest = newest;
    }

    setState(SdState::Ready, usesFilePlayback() ? "Pick a clip" : "Live");

    // The event index is kept per local day. Newest first, since that is the
    // day the browser opens on.
    if (playbackOptions().eventKinds) {
        std::deque<std::string> days;
        {
            std::scoped_lock lock(clipsMutex_);
            for (auto it = clips_.rbegin(); it != clips_.rend(); ++it) {
                const std::string day = localDayStamp(it->start);
                if (days.empty() || days.back() != day) {
                    days.push_back(day);
                }
            }
        }
        std::scoped_lock lock(commandMutex_);
        eventDays_ = std::move(days);
    }
}

void SdPlayer::loadEventDay(const std::string& day) {
    const Json answer = Bridge::instance().streamCommand(
        stream(), {{"method", "recordings.events"}, {"day", day}});
    if (!responseOk(answer)) {
        // Not worth an error on screen: the clips still play, and the plain
        // event mark from the recording index is still shown.
        XV_WARN("{}: no event index for {}: {}", camera_.label(), day, responseError(answer));
        return;
    }

    const Json events = answer.value("events", Json::array());
    size_t marked = 0;
    {
        std::scoped_lock lock(clipsMutex_);
        for (const auto& entry : events) {
            const int64_t at = entry.value("start", int64_t{0});
            const int32_t kind = entry.value("kind", kSdKindPlain);
            const auto after = std::upper_bound(
                clips_.begin(), clips_.end(), at,
                [](int64_t instant, const SdClip& c) { return instant < c.start; });
            if (after == clips_.begin()) {
                continue;
            }
            SdClip& clip = *std::prev(after);
            if (at >= clip.end()) {
                continue; // in a gap between recordings
            }
            if (sdKindPriority(kind) > sdKindPriority(clip.kind)) {
                if (clip.kind == kSdKindNone) {
                    marked++;
                }
                clip.kind = kind;
            }
        }
    }
    eventsVersion_.fetch_add(1, std::memory_order_acq_rel);
    XV_INFO("{}: {} events on {}, {} more clips marked", camera_.label(), events.size(), day,
            marked);
}

void SdPlayer::onFrame(const uint8_t* data, const XmbFrame& meta, VideoDecoder& decoder,
                       D3D11Context& gpu) {
    if (!decoder.isOpen()) {
        std::string error;
        if (!decoder.open(gpu, meta.codec, error)) {
            XV_ERROR("{}: {}", camera_.label(), error);
            setError(error);
            return;
        }
    }

    const bool resetDecoder = trackPosition(meta);
    if (awaitingFirstFrame_.load(std::memory_order_acquire)) {
        // Play has been asked for but the camera has not switched yet. Dropping
        // these frames keeps the last camera's picture (and the live GOP) off
        // the texture until the recording actually starts.
        return;
    }

    if (resetDecoder) {
        // Live and recorded footage are different streams on the same socket.
        // Continuing a GOP across that jump produces a frozen or corrupt
        // picture, which is what "back to live" looked like on the CW400.
        decoder.flush();
        if (meta.keyframe == 0) {
            return;
        }
    }

    decoder.decode(data, meta.size, meta.pts_ms,
                   [this](const AVFrame* frame) { onDecodedFrame(frame); });

    std::scoped_lock lock(statusMutex_);
    status_.framesDecoded = decoder.framesDecoded();
}

bool SdPlayer::trackPosition(const XmbFrame& meta) {
    // Nothing is playing, so the picture is live and has no place on the card's
    // timeline. A jump here is the camera coming back from a recording.
    if (playingFrom_.load(std::memory_order_acquire) == 0) {
        const bool jumped = lastPts_ >= 0 && (meta.pts_ms > lastPts_ + kResetThresholdMs ||
                                              meta.pts_ms < lastPts_ - kResetThresholdMs);
        lastPts_ = meta.pts_ms;
        return jumped;
    }

    const bool wentBackwards = lastPts_ >= 0 && meta.pts_ms < lastPts_ - kResetThresholdMs;
    // The switch to a recording is not always backwards. A playback that
    // starts inside a clip begins at its offset, ahead of a short live clock,
    // and some cameras (the 2K Pro) run their live clock below zero, so every
    // recording is ahead of it. Forwards counts only while waiting for that
    // switch: once playing, a clip boundary is always a restart at zero.
    const bool wentForwards = lastPts_ >= 0 && meta.pts_ms > lastPts_ + kResetThresholdMs;
    lastPts_ = meta.pts_ms;

    bool switched = false;
    if (awaitingFirstFrame_.load(std::memory_order_acquire) && !wentBackwards) {
        if (wentForwards) {
            switched = true;
        } else if (meta.keyframe != 0) {
            // No jump at all: the new recording's timestamps happen to sit
            // next to the old ones, as when stepping a minute ahead lands on
            // the same offset in the next clip. Frames still in flight from
            // before the request are long gone once it has been answered for
            // this long, so the next keyframe is the recording's -- provided
            // its timestamp fits the clip, since a recorded one is counted from
            // the clip's start and one outside it is still the live picture.
            constexpr int64_t kInFlightMs = 700;
            const int64_t answered = playAnsweredMs_.load(std::memory_order_acquire);
            const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
            int64_t clipMs = 0;
            {
                std::scoped_lock lock(clipsMutex_);
                if (currentClip_ < clips_.size()) {
                    clipMs = int64_t{clips_[currentClip_].duration} * 1000;
                }
            }
            switched = answered != 0 && now - answered > kInFlightMs &&
                       meta.pts_ms >= 0 && meta.pts_ms <= clipMs + 2000;
        }
    }

    if (wentBackwards || switched) {
        if (awaitingFirstFrame_.exchange(false, std::memory_order_acq_rel)) {
            // The first jump back is the switch away from the live picture, not
            // the end of a clip: the camera was counting from its own uptime
            // and starts again at zero for the recording.
        } else {
            // Every later one is a clip boundary. The camera plays straight on
            // into the next recording and says so only by starting its
            // timestamps again.
            std::scoped_lock lock(clipsMutex_);
            if (currentClip_ + 1 < clips_.size()) {
                currentClip_++;
            }
        }
        return true;
    }
    if (awaitingFirstFrame_.load(std::memory_order_acquire)) {
        // Frames from before the switch, still in flight. They belong to the
        // live picture and would otherwise be dated as recorded footage.
        return false;
    }

    int64_t start = 0;
    {
        std::scoped_lock lock(clipsMutex_);
        if (currentClip_ < clips_.size()) {
            start = clips_[currentClip_].start;
        }
    }
    if (start == 0) {
        return false;
    }

    std::scoped_lock lock(statusMutex_);
    status_.position = start + meta.pts_ms / 1000;
    return false;
}

void SdPlayer::onDecodedFrame(const AVFrame* frame) {
    if (awaitingFirstFrame_.load(std::memory_order_acquire)) {
        // Live (or previous-clip) frames still in flight after a play request.
        // Showing them is how the picture used to jump to the wrong camera or
        // a half-decoded GOP when the card was asked for a different recording.
        return;
    }
    AVFrame* copy = av_frame_alloc();
    if (copy == nullptr) {
        return;
    }

    // A reference rather than a pixel copy: this bumps the refcount on the
    // decoder's D3D11 surface so it outlives the render thread's use of it.
    if (av_frame_ref(copy, frame) < 0) {
        av_frame_free(&copy);
        return;
    }

    {
        std::scoped_lock lock(statusMutex_);
        status_.width = frame->width;
        status_.height = frame->height;
    }

    std::scoped_lock lock(frameMutex_);
    if (pendingFrame_ != nullptr) {
        av_frame_free(&pendingFrame_);
    }
    pendingFrame_ = copy;
}

void SdPlayer::serviceAudio(const uint8_t* data, const XmbFrame& meta) {
    AudioPlayer* speaker = speaker_.load(std::memory_order_acquire);
    if (speaker == nullptr) {
        // Closed here rather than in mute() so that the decoder is only ever
        // touched by the thread that feeds it.
        audioDecoder_.close();
        return;
    }

    if (!audioDecoder_.isOpen()) {
        std::string error;
        if (!audioDecoder_.open(meta.codec, meta.sample_rate, error)) {
            XV_WARN("{}: cannot play the recording's sound: {}", camera_.label(), error);
            mute();
            return;
        }
    }

    audioDecoder_.decode(data, meta.size,
                         [speaker](const AVFrame* frame) { speaker->submit(frame); });
}

bool SdPlayer::present(D3D11Context& gpu, VideoFrameTexture& texture) {
    if (dropPicture_.exchange(false)) texture.reset();
    AVFrame* frame = nullptr;
    AVFrame* other = nullptr;
    bool clear = false;
    {
        std::scoped_lock lock(frameMutex_);
        std::swap(frame,pendingFrame_);
        std::swap(other,pendingOther_);
        std::swap(clear,clearOther_);
    }
    if (clear) otherTexture_.reset();
    if (other) {
        otherTexture_.update(gpu,other);
        av_frame_free(&other);
    }
    if (frame == nullptr) {
        return false;
    }

    const bool updated = texture.update(gpu, frame);
    av_frame_free(&frame);
    return updated;
}

std::vector<SdClip> SdPlayer::clips() const {
    std::scoped_lock lock(clipsMutex_);
    return clips_;
}

size_t SdPlayer::clipCount() const {
    std::scoped_lock lock(clipsMutex_);
    return clips_.size();
}

void SdPlayer::play(int64_t instant) {
    if (usesFilePlayback()) {
        fileAbort_ = true;
        filePaused_ = false;
        fileSignal_.notify_all();
    }
    requestPlay(instant, false);
}

void SdPlayer::requestPlay(int64_t instant, bool keepPicture) {
    // Drop the picture now, before the camera has answered. Otherwise the last
    // frame of the previous clip (or the previous camera) stays on screen while
    // the request is in flight, and the decoder will try to continue a GOP
    // across two recordings. Carrying on after a pause keeps it instead: it is
    // the very moment the recording will resume from, and frames are held
    // back until the camera has switched either way.
    if (!keepPicture) {
        invalidatePicture();
    }
    awaitingFirstFrame_.store(true, std::memory_order_release);
    {
        std::scoped_lock lock(commandMutex_);
        playWanted_ = instant;
        pauseWanted_ = false;
    }
    commandSignal_.notify_all();
}

void SdPlayer::pause() {
    if (!seeksInClip()) {
        return;
    }
    {
        std::scoped_lock lock(statusMutex_);
        if (status_.state != SdState::Playing) {
            return;
        }
    }
    if (usesFilePlayback()) {
        // The command thread may be blocked downloading a later clip; pausing
        // is local to the decoder and must not send playback.pause over CS2.
        if (!filePlaying_.load()) return;
        filePaused_ = true;
        if (auto* sp = speaker_.load()) sp->reset();
        setState(SdState::Paused, "Paused");
        fileSignal_.notify_all();
        commandSignal_.notify_all();
        return;
    }
    {
        std::scoped_lock lock(commandMutex_);
        pauseWanted_ = true;
    }
    commandSignal_.notify_all();
}

void SdPlayer::resume() {
    int64_t at = 0;
    {
        std::scoped_lock lock(statusMutex_);
        if (status_.state != SdState::Paused) {
            return;
        }
        at = status_.position > 0 ? status_.position : status_.requested;
    }
    if (usesFilePlayback() && filePlaying_.load()) {
        filePaused_ = false;
        setState(SdState::Playing, "Playing");
        fileSignal_.notify_all();
        commandSignal_.notify_all();
        return;
    }
    if (at > 0) {
        requestPlay(at, true);
    }
}

void SdPlayer::setSpeed(int speed) {
    speed = std::max(speed, 1);
    if (speed_.exchange(speed, std::memory_order_acq_rel) == speed) {
        return;
    }
    // A paused recording takes the new rate when it carries on; a playing one
    // is asked for again from where it is, as the camera has no rate change
    // of its own that this knows how to send.
    int64_t at = 0;
    {
        std::scoped_lock lock(statusMutex_);
        if (status_.state != SdState::Playing) {
            return;
        }
        at = status_.position > 0 ? status_.position : status_.requested;
    }
    if (at > 0) {
        requestPlay(at, true);
    }
}

void SdPlayer::togglePause() {
    if (usesFilePlayback()) {
        std::scoped_lock lock(statusMutex_);
        if (!filePlaying_ || (status_.state != SdState::Playing && status_.state != SdState::Paused)) return;
        filePaused_ = !filePaused_.load();
        status_.state = filePaused_ ? SdState::Paused : SdState::Playing;
        status_.message = filePaused_ ? "Paused" : "Playing";
        fileSignal_.notify_all();
        return;
    }
    SdState state = SdState::Idle;
    {
        std::scoped_lock lock(statusMutex_);
        state = status_.state;
    }
    if (state == SdState::Paused) {
        resume();
    } else if (state == SdState::Playing) {
        pause();
    }
}

void SdPlayer::stop() {
    if (usesFilePlayback()) { filePaused_ = false; fileAbort_ = true; fileSignal_.notify_all(); }
    awaitingFirstFrame_.store(false, std::memory_order_release);
    {
        std::scoped_lock lock(commandMutex_);
        playWanted_ = -1;
        pauseWanted_ = false;
    }
    commandSignal_.notify_all();
}

int64_t SdPlayer::skipClip(int delta) {
    if (delta == 0) {
        return 0;
    }

    int64_t at = 0;
    {
        std::scoped_lock lock(statusMutex_);
        at = status_.position > 0 ? status_.position : status_.requested;
    }

    int64_t start = 0;
    {
        std::scoped_lock lock(clipsMutex_);
        if (clips_.empty()) {
            return 0;
        }

        size_t index = 0;
        if (at > 0) {
            const auto after = std::upper_bound(
                clips_.begin(), clips_.end(), at,
                [](int64_t instant, const SdClip& c) { return instant < c.start; });
            if (after != clips_.begin()) {
                index = static_cast<size_t>(std::distance(clips_.begin(), std::prev(after)));
            }
        }

        const int64_t next = static_cast<int64_t>(index) + delta;
        if (next < 0 || next >= static_cast<int64_t>(clips_.size())) {
            return 0;
        }
        start = clips_[static_cast<size_t>(next)].start;
    }

    play(start);
    return start;
}

int64_t SdPlayer::seekBy(int64_t seconds) {
    int64_t at = 0;
    {
        std::scoped_lock lock(statusMutex_);
        at = status_.position > 0 ? status_.position : status_.requested;
    }
    if (at <= 0 || seconds == 0) {
        return 0;
    }

    int64_t target = at + seconds;
    {
        std::scoped_lock lock(clipsMutex_);
        if (clips_.empty()) {
            return 0;
        }
        // Kept on the card: before the oldest clip there is nothing to ask
        // for, and past the newest the camera is still writing.
        const auto end = clips_.back().start + (usesFilePlayback() ? std::max(0,clips_.back().duration-1) : 0);
        target = std::clamp(target, clips_.front().start, end);
    }

    play(target);
    return target;
}

void SdPlayer::setPeerOffsetMs(int offset) {
    if (canProbeLens2() && status().state == SdState::Ready)
        peerOffsetMs_ = std::clamp(offset, -3000, 3000);
}

std::vector<SdPlayer::SaveJob> SdPlayer::currentPairJobs() {
    if (!remoteSD() || !paired() || fileAbort_.load() || stopping_.load()) return {};
    std::shared_ptr<OtherFile> primary;
    std::shared_ptr<PeerBatch> batch;
    {
        std::scoped_lock lock(fileMutex_);
        primary = activePairFile_;
        batch = activePairBatch_;
    }
    const auto s = status();
    if (!primary || !batch || batch->loading ||
        (s.state != SdState::Playing && s.state != SdState::Paused) ||
        s.position < primary->clip.start || s.position >= primary->clip.end()) return {};
    std::scoped_lock lock(batch->mutex);
    if (batch->files.empty()) return {};
    std::vector<SaveJob> jobs;
    jobs.push_back({primary->clip, 0, primary, camera_.label() + " (lens 1)"});
    for (const auto& peer : batch->files) {
        if (std::none_of(jobs.begin(), jobs.end(), [&](const SaveJob& j) {
            return j.channel == 10 && j.clip.start == peer->clip.start;
        })) jobs.push_back({peer->clip, 10, peer, camera_.label() + " (lens 2)"});
    }
    return jobs;
}

bool SdPlayer::canSaveBoth() {
    return !saveBusy_.load() && !currentPairJobs().empty();
}

void SdPlayer::saveBothCurrent(std::filesystem::path directory) {
    queueSaves(currentPairJobs(), std::move(directory));
}

void SdPlayer::saveClips(std::vector<SdClip> clips, std::filesystem::path directory) {
    std::vector<SaveJob> jobs;
    jobs.reserve(clips.size());
    for (const auto& clip : clips) jobs.push_back({clip, fileChannel(), {}, camera_.label()});
    queueSaves(std::move(jobs), std::move(directory));
}

void SdPlayer::queueSaves(std::vector<SaveJob> jobs, std::filesystem::path directory) {
    if (jobs.empty() || directory.empty() || !running_.load() || stopping_.load()) return;
    {
        std::scoped_lock lock(saveMutex_);
        // Do not replace the target folder or counters of an in-flight batch.
        if (saveBusy_.load()) return;
        saveBusy_ = true;
        std::scoped_lock status(statusMutex_);
        status_.saving = true;
        status_.saveDone = 0;
        status_.saveFailed = 0;
        status_.saveTotal = jobs.size();
        status_.saveMessage = "Saving clips";
        saveDirectory_ = std::move(directory);
        for (auto& job : jobs) saveQueue_.push_back(std::move(job));
    }
    saveSignal_.notify_all();
}

void SdPlayer::saveLoop() {
    while (!stopping_.load(std::memory_order_acquire)) {
        SaveJob job;
        std::filesystem::path directory;
        {
            std::unique_lock lock(saveMutex_);
            saveSignal_.wait(lock, [this] { return stopping_.load() || !saveQueue_.empty(); });
            if (stopping_.load()) return;
            job = std::move(saveQueue_.front());
            saveQueue_.pop_front();
            directory = saveDirectory_;
        }
        const bool ok = saveOne(job, directory);
        {
            std::scoped_lock lock(saveMutex_, statusMutex_);
            ++status_.saveDone;
            if (!ok) ++status_.saveFailed;
            if (saveQueue_.empty()) {
                status_.saving = false;
                status_.saveMessage = status_.saveFailed ? "Download completed with errors" : "Saved clips";
                saveBusy_ = false;
            }
        }
        commandSignal_.notify_all();
    }
}

bool SdPlayer::saveOne(const SaveJob& job, const std::filesystem::path& directory) {
    const auto& clip = job.clip;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) { XV_WARN("SD: cannot create download directory: {}", ec.message()); return false; }
    // Never overwrite an earlier recording, even when the name collides.
    const auto name = std::format("{} {}.mp4", safeFileStem(job.label), clipStamp(clip.start));
    std::filesystem::path dest;
    try { dest = uniqueDestination(directory / pathFromUtf8(name)); }
    catch (const std::filesystem::filesystem_error& e) { XV_WARN("SD: cannot choose download file: {}", e.code().message()); return false; }
    if (std::filesystem::exists(dest, ec) || ec) return false;

    // Paired playback owns the downloaded originals through shared references.
    // Copy, never move, so playback and this export can proceed independently.
    if (job.cached) {
        auto staged = directory / job.cached->path.filename();
        staged += L".partial";
        if (std::filesystem::exists(staged, ec) || ec) return false;
        std::filesystem::copy_file(job.cached->path, staged, std::filesystem::copy_options::none, ec);
        if (!ec && !stopping_.load()) std::filesystem::rename(staged, dest, ec);
        else if (!ec) ec = std::make_error_code(std::errc::operation_canceled);
        if (ec) {
            std::error_code cleanup;
            std::filesystem::remove(staged, cleanup);
            XV_WARN("SD: paired export failed: {}", ec.message());
            return false;
        }
        XV_INFO("SD: cached paired clip saved successfully");
        return true;
    }

    std::filesystem::path temp;
    std::string error;
    if (!fetchRecordingFile(clip, job.channel, temp, error)) {
        if (!temp.empty()) std::filesystem::remove(temp, ec);
        XV_WARN("SD: clip download failed: {}", error);
        return false;
    }
    if (stopping_.load()) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    std::filesystem::rename(temp, dest, ec);
    if (ec) {
        // Move can cross volumes. copy_file with none refuses collisions.
        // Stage a cross-volume copy in the chosen directory so an interrupted
        // copy cannot appear as a finished recording.
        auto staged = directory / temp.filename();
        staged += L".partial";
        std::error_code cleanup;
        if (std::filesystem::exists(staged, cleanup) || cleanup) {
            std::filesystem::remove(temp, cleanup);
            return false;
        }
        std::filesystem::copy_file(temp, staged, std::filesystem::copy_options::none, ec);
        if (!ec) std::filesystem::rename(staged, dest, ec);
        if (ec) std::filesystem::remove(staged, cleanup);
        std::filesystem::remove(temp, cleanup);
    }
    if (ec) {
        XV_WARN("SD: could not keep downloaded clip: {}", ec.message());
        return false;
    }
    XV_INFO("SD: clip saved successfully");
    return true;
}

void SdPlayer::probeLens2() {
    if (!canProbeLens2() || saveBusy_.load() || !running_.load()) return;
    {
        std::scoped_lock lock(statusMutex_);
        if (status_.lensProbeBusy || status_.state != SdState::Ready) return;
        status_.lensProbeBusy = true;
        status_.lensProbeMessage = "Reading lens 2 catalogue (no video)";
    }
    {
        std::scoped_lock lock(commandMutex_);
        lensProbeWanted_ = true;
    }
    commandSignal_.notify_all();
}

void SdPlayer::runLensProbe() {
    const auto reply = Bridge::instance().streamCommand(stream(), {{"method", "recordings.lens2Info"}});
    std::string result;
    if (responseOk(reply)) {
        result = std::format("Lens 2: channel 10, {} clips, {} distinct starts (channel 0: {})",
            reply.value("secondary", size_t{}), reply.value("distinct", size_t{}),
            reply.value("primary", size_t{}));
    } else {
        result = "Lens 2: " + responseError(reply);
    }
    XV_INFO("CS2 SD: {}", result);
    std::scoped_lock lock(statusMutex_);
    status_.lensProbeBusy = false;
    status_.lensProbeMessage = result;
}

void SdPlayer::listen(AudioPlayer* speaker) {
    speaker_.store(speaker, std::memory_order_release);
    std::scoped_lock lock(statusMutex_);
    status_.audible = speaker != nullptr;
}

void SdPlayer::mute() {
    listen(nullptr);
}

SdPlayer::Status SdPlayer::status() const {
    std::scoped_lock lock(statusMutex_);
    return status_;
}

void SdPlayer::setState(SdState state, const std::string& message) {
    std::scoped_lock lock(statusMutex_);
    status_.state = state;
    status_.message = message;
    if (state != SdState::Failed) {
        status_.error.clear();
    }
}

void SdPlayer::setError(const std::string& error) {
    std::scoped_lock lock(statusMutex_);
    if (status_.error != error) {
        XV_WARN("{}: {}", camera_.label(), error);
    }
    status_.state = SdState::Failed;
    status_.error = error;
    status_.message = error;
}

void SdPlayer::invalidatePicture() {
    dropPicture_.store(true, std::memory_order_release);
    std::scoped_lock lock(frameMutex_);
    av_frame_free(&pendingOther_);
    clearOther_ = true;
    if (pendingFrame_ != nullptr) {
        av_frame_free(&pendingFrame_);
    }
}

bool SdPlayer::usesFilePlayback() const {
    // CS2 SD beta shows only downloaded clips, never the live picture.
    if (remoteSD()) return true;
    // Avoid assuming a firmware-specific seek command on these two models.
    if (experimentalDualSd(camera_.model)) return !nativeDual();
    // The second lens is fetched clip by clip over RDT rather than streamed.
    // Streaming it is not refused -- the camera answers a well-formed request
    // with filefound and vchn 10 -- but it is not dependable: repeated attempts
    // against a CW500 gave one clean play, one filefound that sent no frames
    // at all, one silence and one dropped session. The file transfer answered
    // every time and hands over a complete MP4, so that is what this uses.
    //
    // It also means the live frames arriving on this socket are the *other*
    // lens, and the reader drops them rather than showing them as playback.
    return isDualLens(camera_.model) && !camera_.channel.empty() && camera_.channel != "0";
}

uint32_t SdPlayer::fileChannel() const {
    return storageChannel_.load();
}

bool SdPlayer::commandInterrupted() {
    std::scoped_lock lock(commandMutex_);
    return playWanted_ != 0;
}

bool SdPlayer::fetchRecordingFile(const SdClip& clip, uint32_t channel, std::filesystem::path& path,
                                 std::string& error) {
    const Json answer = Bridge::instance().streamCommand(
        stream(), {
                      {"method", remoteSD() && canProbeLens2() && channel == 10 ? "recordings.peer.file" : "recordings.file"},
                      {"start", clip.start},
                      {"channel", channel},
                  });
    if (remoteSD()) {
        XV_INFO("{}: CS2 SD file channel={} ok={} found={} bytes={}", camera_.label(), channel,
                responseOk(answer), answer.value("found", false), answer.value("size", uint64_t{0}));
    } else {
        XV_INFO("{}: recordings.file start={} channel={} -> {}", camera_.label(), clip.start, channel,
                answer.dump());
    }
    if (!responseOk(answer)) {
        error = responseError(answer);
        return false;
    }
    if (!answer.value("found", false)) {
        error = "The camera no longer has that recording";
        return false;
    }
    const std::string stored = answer.value("path", std::string{});
    if (stored.empty()) {
        error = "The camera sent a recording with no file";
        return false;
    }
    path = std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(stored.data()), stored.size()));
    return true;
}

void SdPlayer::setPaired(bool enable) {
    dualEnabled_ = enable;
    if (!enable) {
        std::scoped_lock lock(frameMutex_);
        av_frame_free(&pendingOther_);
        clearOther_ = true;
        if(!nativeDual()) return;
    }
    const auto st = status();
    const auto at = st.position > 0 ? st.position : st.requested;
    if (at > 0 && (st.state == SdState::Playing || st.state == SdState::Paused)) play(at);
}

// Both indexes and transfers share the existing camera session, on commandThread_.
void SdPlayer::pairFiles(FileJob& job) {
    struct Finish {
        PeerBatch& batch;
        ~Finish() { batch.loading = false; }
    } finish{*job.batch};
    if (!paired()) { cachedOther_.reset(); return; }
    if (indexTried_ && otherIndex_.empty()) { job.batch->failed = true; return; }
    if (otherIndex_.empty()) {
        const auto readIndex = [&](uint32_t channel) {
            otherChannel_ = channel;
            XV_INFO("SD peer: requesting index channel={}",channel);
            Json r = Bridge::instance().streamCommand(stream(),
                {{"method",remoteSD() ? "recordings.peer.list" : "recordings.other"},{"channel",channel}});
            XV_INFO("SD peer: channel={} ok={} clips={}", channel, responseOk(r),
                    r.contains("clips") ? r["clips"].size() : 0);
            if (!responseOk(r) || !r.contains("clips") || !r["clips"].is_array()) return;
            for (const auto& e : r["clips"]) {
                if (!e.is_object()) continue;
                SdClip c{e.value("start",int64_t{}),e.value("duration",int32_t{})};
                if (c.start > 0 && c.duration > 0) otherIndex_.push_back(c);
            }
        };
        readIndex(fileChannel() == 0 ? 10 : 0);
        if (otherIndex_.empty() && otherChannel_ == 10 && !remoteSD() && !stopping_ && !commandInterrupted())
            readIndex(1);
        indexTried_ = !commandInterrupted() && !stopping_;
        std::sort(otherIndex_.begin(), otherIndex_.end(),
            [](auto& a,auto& b){ return a.start < b.start; });
        if (otherIndex_.empty()) { job.batch->failed = true; return; }
    }
    const auto from = dual::peerTimeMs(job.clip.start * 1000 + job.seekMs, job.peerOffsetMs);
    const auto until = dual::peerTimeMs((job.clip.start + job.clip.duration) * 1000, job.peerOffsetMs);
    size_t peerCount = 0;
    for (const auto& c : otherIndex_) {
        if (c.start * 1000 >= until) break;
        if (!dual::overlapsMs(c.start,c.duration,from,until)) continue;
        if (!paired() || stopping_ || commandInterrupted()) return;
        if (remoteSD() && ++peerCount > 3) { job.batch->failed = true; break; }
        if (!cachedOther_ || cachedOther_->clip.start != c.start) {
            auto f = std::make_shared<OtherFile>();
            f->clip = c;
            std::string err;
            if (!fetchRecordingFile(c, otherChannel_, f->path, err)) {
                job.batch->failed = true;
                continue;
            }
            cachedOther_ = f;
        }
        std::scoped_lock lock(job.batch->mutex);
        job.batch->files.push_back(cachedOther_);
    }
}

// Read only as far as the primary frame. Keep one look-ahead packet across ticks.
namespace {
struct OtherReader {
    AVFormatContext* fmt = nullptr;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* last = nullptr;
    VideoDecoder decoder;
    int streamId = -1;
    int64_t start = -1, first = AV_NOPTS_VALUE, lastMs = -1;
    bool failed = false;
    ~OtherReader() {
        av_packet_free(&pkt);
        av_frame_free(&last);
        avformat_close_input(&fmt);
    }
    void open(D3D11Context& gpu, const std::filesystem::path& path, int64_t sec) {
        decoder.close();
        av_frame_free(&last);
        avformat_close_input(&fmt);
        start = sec;
        first = AV_NOPTS_VALUE;
        lastMs = -1;
        failed = true;
        if (!pkt) return;
        av_packet_unref(pkt);
        if (avformat_open_input(&fmt, utf8Of(path).c_str(), nullptr, nullptr) < 0 ||
            avformat_find_stream_info(fmt,nullptr) < 0) return;
        streamId = av_find_best_stream(fmt,AVMEDIA_TYPE_VIDEO,-1,-1,nullptr,0);
        std::string error;
        if (streamId >= 0) failed = !decoder.open(gpu,fmt->streams[streamId]->codecpar,error);
    }
    AVFrame* at(int64_t target, const std::atomic<bool>& abort) {
        if (failed) return nullptr;
        const auto ms = [&](int64_t p) {
            return av_rescale_q(p,fmt->streams[streamId]->time_base,AVRational{1,1000});
        };
        while (!abort.load()) {
            if (!pkt->size && av_read_frame(fmt,pkt) < 0) break;
            auto pts = pkt->pts == AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
            if (pkt->stream_index != streamId || pts == AV_NOPTS_VALUE) {
                av_packet_unref(pkt); continue;
            }
            if (first == AV_NOPTS_VALUE) first = ms(pts);
            const auto time = dual::relativeMs(ms(pts),first);
            if (time > target) break;
            decoder.decode(pkt,[&](const AVFrame* frame) {
                lastMs = frame->pts == AV_NOPTS_VALUE ? time : dual::relativeMs(ms(frame->pts),first);
                av_frame_free(&last);
                last = av_frame_clone(frame);
            });
            av_packet_unref(pkt);
        }
        return last && dual::visible(lastMs,target) ? av_frame_clone(last) : nullptr;
    }
};
}

bool SdPlayer::enqueueClip(size_t index, bool reportError, FileJob& job, int64_t instant) {
    SdClip clip;
    {
        std::scoped_lock lock(clipsMutex_);
        if (index >= clips_.size()) {
            return false;
        }
        clip = clips_[index];
    }

    std::filesystem::path path;
    std::string error;
    if (!fetchRecordingFile(clip, fileChannel(), path, error)) {
        if (reportError && !stopping_.load(std::memory_order_acquire) && !commandInterrupted()) {
            setError(error);
        }
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
        return false;
    }
    if (stopping_.load(std::memory_order_acquire) || commandInterrupted()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return false;
    }

    job.path = std::move(path);
    job.clip = clip;
    job.index = index;
    if (instant > clip.start && instant < clip.start + clip.duration)
        job.seekMs = (instant - clip.start) * 1000;
    // In the remote paired test, finish the peer download before the main
    // file starts. Relay throughput is variable: late peer frames would
    // otherwise miss most of the selected clip. LAN keeps its existing path.
    if (remoteSD() && paired()) {
        job.peerOffsetMs = peerOffsetMs_.load();
        if (reportError) {
            otherLoading_ = true;
            setState(SdState::Playing, "CS2: fetching synchronized lens 2");
        }
        pairFiles(job);
        if (reportError) {
            otherLoading_ = false;
            otherFailed_ = job.batch->failed.load();
        }
        if (stopping_.load(std::memory_order_acquire) || commandInterrupted()) {
            std::error_code ec;
            std::filesystem::remove(job.path, ec);
            job.path.clear();
            return false;
        }
        job.primaryFile = std::make_shared<OtherFile>();
        job.primaryFile->clip = job.clip;
        job.primaryFile->path = job.path;
    }
    {
        std::scoped_lock lock(fileMutex_);
        fileQueue_.push_back(job);
    }
    // Only the file thread owns the primary temporary file after publication.
    job.path.clear();
    job.primaryFile.reset();
    fileSignal_.notify_all();
    return true;
}

void SdPlayer::clearFileQueue() {
    std::deque<FileJob> leftover;
    {
        std::scoped_lock lock(fileMutex_);
        leftover.swap(fileQueue_);
    }
    std::error_code ec;
    for (const auto& job : leftover) {
        if (!job.primaryFile) std::filesystem::remove(job.path, ec);
    }
}

void SdPlayer::abortFilePlayback() {
    fileAbort_.store(true, std::memory_order_release);
    clearFileQueue();
    fileSignal_.notify_all();

    std::unique_lock lock(fileMutex_);
    fileSignal_.wait(lock, [this] {
        return stopping_.load(std::memory_order_acquire) ||
               !fileBusy_.load(std::memory_order_acquire);
    });
    if (!stopping_.load(std::memory_order_acquire)) {
        fileAbort_.store(false, std::memory_order_release);
    }
}

void SdPlayer::runFilePlayback(int64_t instant) {
    abortFilePlayback();
    if (stopping_ || commandInterrupted()) return;
    filePlaying_ = false;
    filePaused_ = false;
    invalidatePicture();
    {
        std::scoped_lock lock(statusMutex_);
        status_.position = 0;
        status_.requested = instant;
    }
    size_t index = 0;
    SdClip clip;
    {
        std::scoped_lock lock(clipsMutex_);
        const auto after = std::upper_bound(
            clips_.begin(), clips_.end(), instant,
            [](int64_t t, const SdClip& c) { return t < c.start; });
        if (after == clips_.begin()) {
            setError("The card holds nothing that far back");
            return;
        }
        const auto found = std::prev(after);
        clip = *found;
        index = static_cast<size_t>(std::distance(clips_.begin(), found));
    }

    if (clip.duration > 0 && instant >= clip.start + clip.duration) {
        setError("Sin grabación de la lente seleccionada en ese instante");
        return;
    }
    setState(SdState::Playing, "Fetching the recording");

    otherFailed_ = false;
    FileJob firstJob;
    if (!enqueueClip(index, true, firstJob, instant)) {
        filePlaying_.store(false, std::memory_order_release);
        return;
    }

    filePlaying_.store(true, std::memory_order_release);

    playingFrom_.store(clip.start, std::memory_order_release);
    {
        std::scoped_lock lock(statusMutex_);
        status_.requested = clip.start;
    }
    setState(SdState::Playing, "Playing");
    XV_INFO("{}: playing lens {} from {} ({}s) via file download", camera_.label(),
            fileChannel(), clip.start, clip.duration);

    // RDT commands remain serial, but the primary is already decoding.
    if (!remoteSD() || !paired()) pairFiles(firstJob);
    firstJob.batch.reset();
    size_t next = index + 1;
    size_t total = 0;
    {
        std::scoped_lock lock(clipsMutex_);
        total = clips_.size();
    }
    // Continuous mode is chosen when playback starts. Cache at most one
    // successor; an explicitly requested save takes priority at the next
    // transaction boundary. A transfer already in flight may finish.
    const bool keepGoing = !remoteSD() || continuous();
    if (!keepGoing) total = next;
    bool prefetchFailed = false;

    while (!stopping_.load(std::memory_order_acquire) && !commandInterrupted()) {
        size_t queued = 0;
        bool busy = false;
        {
            std::scoped_lock lock(fileMutex_);
            queued = fileQueue_.size();
            busy = fileBusy_.load(std::memory_order_acquire);
        }
        if (sd::shouldPrefetch(keepGoing, filePaused_.load(),
                               remoteSD() && saveBusy_.load(), queued, next, total)) {
            if (remoteSD()) XV_INFO("CS2 SD: prefetching next clip");
            FileJob nextJob;
            if (!enqueueClip(next, false, nextJob)) {
                prefetchFailed = true;
                next = total;
                continue;
            }
            if (!remoteSD() || !paired()) pairFiles(nextJob);
            nextJob.batch.reset();
            ++next;
            continue;
        }
        if (queued == 0 && !busy && next >= total) break;

        std::unique_lock lock(commandMutex_);
        commandSignal_.wait_for(lock, std::chrono::milliseconds(100), [this] {
            return stopping_.load(std::memory_order_acquire) || playWanted_ != 0;
        });
    }

    if (stopping_.load(std::memory_order_acquire) || commandInterrupted()) {
        return;
    }

    abortFilePlayback();
    filePlaying_.store(false, std::memory_order_release);
    playingFrom_.store(0, std::memory_order_release);
    invalidatePicture();
    {
        std::scoped_lock lock(statusMutex_);
        status_.position = 0;
        status_.requested = 0;
    }
    if (prefetchFailed && remoteSD()) {
        setError("CS2: next clip could not be downloaded; select it again");
    } else {
        setState(SdState::Ready, "Pick a clip");
    }
}

void SdPlayer::fileLoop() {
    while (!stopping_.load(std::memory_order_acquire)) {
        FileJob job;
        {
            std::unique_lock lock(fileMutex_);
            fileSignal_.wait(lock, [this] {
                return stopping_.load(std::memory_order_acquire) || !fileQueue_.empty();
            });
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            job = std::move(fileQueue_.front());
            fileQueue_.pop_front();
            activePairFile_ = job.primaryFile;
            activePairBatch_ = job.primaryFile ? job.batch : nullptr;
            fileBusy_.store(true, std::memory_order_release);
        }
        commandSignal_.notify_all();

        playFile(job);

        std::error_code ec;
        if (!job.primaryFile) std::filesystem::remove(job.path, ec);

        {
            std::scoped_lock lock(fileMutex_);
            activePairFile_.reset();
            activePairBatch_.reset();
            fileBusy_.store(false, std::memory_order_release);
        }
        fileSignal_.notify_all();
        commandSignal_.notify_all();
    }
}

void SdPlayer::playFile(const FileJob& job) {
    if (gpu_ == nullptr) {
        return;
    }

    AVFormatContext* format = nullptr;
    const std::string target = utf8Of(job.path);
    if (const int rc = avformat_open_input(&format, target.c_str(), nullptr, nullptr); rc < 0) {
        if (!fileAbort_.load(std::memory_order_acquire)) {
            setError("could not open the downloaded recording: " + avError(rc));
        }
        return;
    }

    if (const int rc = avformat_find_stream_info(format, nullptr); rc < 0) {
        avformat_close_input(&format);
        if (!fileAbort_.load(std::memory_order_acquire)) {
            setError("could not read the downloaded recording: " + avError(rc));
        }
        return;
    }

    int videoStream = -1;
    int audioStream = -1;
    for (unsigned int i = 0; i < format->nb_streams; ++i) {
        const AVCodecParameters* parameters = format->streams[i]->codecpar;
        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO && videoStream < 0 &&
            (parameters->codec_id == AV_CODEC_ID_H264 || parameters->codec_id == AV_CODEC_ID_HEVC)) {
            videoStream = static_cast<int>(i);
        }
        if (parameters->codec_type == AVMEDIA_TYPE_AUDIO && audioStream < 0 &&
            avcodec_find_decoder(parameters->codec_id) != nullptr) {
            audioStream = static_cast<int>(i);
        }
    }
    if (videoStream < 0) {
        avformat_close_input(&format);
        setError("the downloaded recording has no supported video");
        return;
    }

    VideoDecoder decoder;
    std::string error;
    if (!decoder.open(*gpu_, format->streams[videoStream]->codecpar, error)) {
        avformat_close_input(&format);
        setError(error);
        return;
    }

    fileAudioDecoder_.close();
    bool audioOpen = false;
    uint64_t audioPackets = 0, audioFrames = 0, outputReadyFrames = 0;
    if (audioStream >= 0) {
        const auto* params = format->streams[audioStream]->codecpar;
        XV_INFO("SD MP4 audio track: codec={} rate={} channels={}",
                avcodec_get_name(params->codec_id), params->sample_rate, params->ch_layout.nb_channels);
    } else {
        XV_INFO("SD MP4 has no supported audio track");
    }

    if (remoteSD()) XV_INFO("CS2 SD: decoding clip (prefetched or selected)");
    currentClip_ = job.index;
    playingFrom_.store(job.clip.start, std::memory_order_release);
    {
        std::scoped_lock lock(statusMutex_);
        status_.requested = job.clip.start;
    }

    // play() raises this so that frames still in flight from the live picture,
    // or from the clip being left, cannot be shown as the recording that was
    // just asked for. On the streamed path trackPosition lowers it when the
    // camera's own frames start arriving. Nothing on this path went through
    // trackPosition -- these frames come from a file that was downloaded after
    // the request -- so it has to be lowered here, and this is the moment it is
    // true: the decoder is open on the requested clip and everything it now
    // produces belongs to it. Leaving it raised makes onDecodedFrame drop every
    // frame, which looks exactly like a clip that plays with a blank picture.
    awaitingFirstFrame_.store(false, std::memory_order_release);

    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr) {
        avformat_close_input(&format);
        setError("out of memory");
        return;
    }

    OtherReader peer;
    otherFailed_ = false;
    otherLoading_ = paired() && job.batch->loading;
    std::vector<std::shared_ptr<OtherFile>> ready;
    auto clockBase = std::chrono::steady_clock::now();
    int64_t basePtsMs = -1;
    bool started = false;

    const auto streamPtsMs = [&](int streamIndex, int64_t pts) {
        return av_rescale_q(pts, format->streams[streamIndex]->time_base, AVRational{1, 1000});
    };

    while (!stopping_.load(std::memory_order_acquire) &&
           !fileAbort_.load(std::memory_order_acquire)) {
        const int rc = av_read_frame(format, packet);
        if (rc == AVERROR_EOF) {
            break;
        }
        if (rc < 0) {
            if (!fileAbort_.load(std::memory_order_acquire)) {
                setError("could not read the downloaded recording: " + avError(rc));
            }
            break;
        }

        const bool isVideo = packet->stream_index == videoStream;
        const bool isAudio = audioStream >= 0 && packet->stream_index == audioStream;
        if (!isVideo && !isAudio) {
            av_packet_unref(packet);
            continue;
        }

        const int64_t rawPts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        const int64_t ptsMs = rawPts == AV_NOPTS_VALUE ? -1 : streamPtsMs(packet->stream_index, rawPts);

        if (isVideo && ptsMs >= 0) {
            if (basePtsMs < 0) {
                basePtsMs = ptsMs;
                clockBase = std::chrono::steady_clock::now();
            }
            const auto offset = dual::relativeMs(ptsMs,basePtsMs);
            if (offset < job.seekMs) {
                decoder.decode(packet, [](const AVFrame*){});
                av_packet_unref(packet);
                continue;
            }
            if (!started) {
                clockBase = std::chrono::steady_clock::now();
                started = true;
            }
            for (;;) {
                if (filePaused_ && !fileAbort_ && !stopping_) {
                    auto begin = std::chrono::steady_clock::now();
                    std::unique_lock lock(fileMutex_);
                    fileSignal_.wait_for(lock,std::chrono::milliseconds(100),[this] {
                        return !filePaused_ || fileAbort_ || stopping_;
                    });
                    clockBase += std::chrono::steady_clock::now() - begin;
                    continue;
                }
                if (stopping_.load(std::memory_order_acquire) ||
                    fileAbort_.load(std::memory_order_acquire)) {
                    break;
                }
                const int64_t elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - clockBase)
                                            .count();
                const int64_t wall = basePtsMs + job.seekMs + elapsed;
                if (ptsMs <= wall + 30) {
                    break;
                }
                std::unique_lock lock(fileMutex_);
                const int64_t waitMs = std::min<int64_t>(20, ptsMs - wall - 30);
                fileSignal_.wait_for(lock, std::chrono::milliseconds(waitMs), [this] {
                    return stopping_.load(std::memory_order_acquire) ||
                           fileAbort_.load(std::memory_order_acquire);
                });
            }
            if (stopping_.load(std::memory_order_acquire) ||
                fileAbort_.load(std::memory_order_acquire)) {
                av_packet_unref(packet);
                break;
            }

            decoder.decode(packet, [&](const AVFrame* frame) {
                const auto shown = frame->pts == AV_NOPTS_VALUE ? offset :
                    dual::relativeMs(streamPtsMs(videoStream,frame->pts),basePtsMs);
                if (shown < job.seekMs || fileAbort_ || awaitingFirstFrame_) return;
                const auto absolute = job.clip.start * 1000 + shown;
                AVFrame* second = nullptr;
                if (paired()) {
                    std::scoped_lock lock(job.batch->mutex);
                    if (ready.size() != job.batch->files.size()) ready = job.batch->files;
                    otherLoading_ = job.batch->loading.load();
                    if (job.batch->failed) otherFailed_ = true;
                }
                if (paired()) for (const auto& f : ready) {
                    const auto target = dual::peerTimeMs(absolute, job.peerOffsetMs) - f->clip.start * 1000;
                    if (target < 0 || target >= f->clip.duration * 1000LL) continue;
                    if (peer.start != f->clip.start) {
                        auto begin = std::chrono::steady_clock::now();
                        peer.open(*gpu_,f->path,f->clip.start);
                        second = peer.at(target,fileAbort_);
                        clockBase += std::chrono::steady_clock::now() - begin;
                    } else second = peer.at(target,fileAbort_);
                    if (peer.failed) otherFailed_ = true;
                    break;
                }
                {
                    std::scoped_lock lock(frameMutex_);
                    if (fileAbort_ || awaitingFirstFrame_ || stopping_) { av_frame_free(&second); return; }
                    av_frame_free(&pendingFrame_);
                    pendingFrame_ = av_frame_clone(frame);
                    av_frame_free(&pendingOther_);
                    pendingOther_ = second;
                    clearOther_ = !second;
                }
                std::scoped_lock lock(statusMutex_);
                status_.width = frame->width;
                status_.height = frame->height;
                status_.position = absolute / 1000;
            });
            {
                std::scoped_lock lock(statusMutex_);
                status_.framesDecoded = decoder.framesDecoded();
            }
        } else if (isAudio && !filePaused_ && (job.seekMs == 0 ||
                   (basePtsMs >= 0 && ptsMs >= basePtsMs + job.seekMs))) {
            AudioPlayer* speaker = speaker_.load(std::memory_order_acquire);
            if (speaker != nullptr) {
                if (!audioOpen) {
                    if (fileAudioDecoder_.open(format->streams[audioStream]->codecpar, error)) {
                        audioOpen = true;
                    } else {
                        XV_WARN("{}: cannot play the recording's sound: {}", camera_.label(), error);
                    }
                }
                if (audioOpen) {
                    ++audioPackets;
                    fileAudioDecoder_.decode(packet, [&](const AVFrame* frame) {
                        ++audioFrames;
                        // Do not feed queued samples after the user mutes or leaves.
                        if (speaker_.load(std::memory_order_acquire) == speaker &&
                            !filePaused_.load(std::memory_order_acquire) &&
                            !fileAbort_.load(std::memory_order_acquire) &&
                            !stopping_.load(std::memory_order_acquire)) {
                            if (speaker->ready()) ++outputReadyFrames;
                            speaker->submit(frame);
                        }
                    });
                }
            } else {
                fileAudioDecoder_.close();
                audioOpen = false;
            }
        }

        av_packet_unref(packet);
    }

    av_packet_free(&packet);
    if (audioStream >= 0) {
        XV_INFO("SD MP4 audio summary: packets={} decoded={} with output ready={}",
                audioPackets, audioFrames, outputReadyFrames);
    }
    fileAudioDecoder_.close();
    avformat_close_input(&format);
}

} // namespace xv
