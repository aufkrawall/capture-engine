#include "video_encoder_internal.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <utility>

#include "common/platform/thread_label.h"
#include "mediaengine/engine/mediaengine_handles.h"

namespace ce::media {
namespace {

constexpr uint64_t kReplayTelemetryIntervalMs = 250;
constexpr uint64_t kReplaySaveJoinTimeoutMs = 30000;
constexpr uint64_t kReplaySavingExpiryMs = 30000;
constexpr uint64_t kReplaySavedExpiryMs = 4000;
constexpr uint64_t kReplayDegradedExpiryMs = 7000;

uint32_t ReplayBufferedMsFromUs(int64_t bufferedUs) {
    const uint64_t ms = static_cast<uint64_t>(std::max<int64_t>(bufferedUs, 0)) / 1000ULL;
    return ms > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(ms);
}

void PublishNotification(RecordingMemory& sharedMem, OverlayNotificationType type, uint64_t expiryMs) {
    auto publication = sharedMem.Publish();
    if (!publication)
        return;
    publication->runtimeState.notificationType.store(static_cast<uint32_t>(type), std::memory_order_release);
    publication->runtimeState.notificationExpiry.store(GetTickCount64() + expiryMs, std::memory_order_release);
}

OverlayNotificationType SavedNotificationType(const ce::mux::ReplayBuffer::SaveResult& result, uint64_t* expiryMs) {
    if (result.videoDegraded && result.audioDegraded) {
        *expiryMs = kReplayDegradedExpiryMs;
        return OverlayNotificationType::ReplaySavedAudioVideoDegraded;
    }
    if (result.audioDegraded) {
        *expiryMs = kReplayDegradedExpiryMs;
        return OverlayNotificationType::ReplaySavedAudioDegraded;
    }
    if (result.videoDegraded) {
        *expiryMs = kReplayDegradedExpiryMs;
        return OverlayNotificationType::ReplaySavedDegraded;
    }
    *expiryMs = kReplaySavedExpiryMs;
    return OverlayNotificationType::ReplaySaved;
}

// Runs on the save worker once the remux finished: records the result for the controller and tells the overlay.
void RecordReplaySaveResult(VideoEncoderReplayState& state, RecordingMemory& sharedMem,
                            const ce::mux::ReplayBuffer::SaveResult& result) {
    const int32_t status = result.saved ? 0 : -12;
    const uint32_t degradedFlags =
        ce::capture_policy::ComposeOutputDegradedFlags(result.videoDegraded, result.audioDegraded);
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.lastResult.sequence += 1;
        state.lastResult.status = status;
        state.lastResult.degradedFlags = degradedFlags;
        state.lastResult.outputPath = result.outputPath;
    }
    if (auto publication = sharedMem.Publish(); publication) {
        publication->runtimeState.PublishReplaySaveResult(status, degradedFlags, result.outputPath.c_str());
    }

    if (!result.saved) {
        const char* detail = result.empty ? "no complete keyframe GOP was buffered"
                                          : (result.errorDetail.empty() ? "remux failed" : result.errorDetail.c_str());
        DLL_Log("[ReplayBuffer] Clip save failed status=%d detail='%s'", status, detail);
        PublishNotification(sharedMem, OverlayNotificationType::ReplayFailed, kReplayDegradedExpiryMs);
        return;
    }

    uint64_t expiryMs = kReplaySavedExpiryMs;
    const OverlayNotificationType type = SavedNotificationType(result, &expiryMs);
    DLL_Log("[ReplayBuffer] Clip saved file='%s' durationUs=%lld videoPackets=%llu videoDegraded=%d audioDegraded=%d",
            ce::privacy::CollapsePathForLog(result.outputPath).c_str(), static_cast<long long>(result.durationUs),
            static_cast<unsigned long long>(result.videoPackets), result.videoDegraded ? 1 : 0,
            result.audioDegraded ? 1 : 0);
    PublishNotification(sharedMem, type, expiryMs);
}

std::filesystem::path ResolveReplayBufferDirectory(const ce::replay::Config& config) {
    if (config.bufferDir.empty())
        return ce::mux::ReplayBuffer::DefaultDiskBufferDirectory();
    return ce::capture_output::ResolveCaptureDirectory(config.bufferDir, ce::capture_output::GetPackageDirectory());
}

int64_t ResolveReplayVideoBitsPerSecond(const VideoConfig& config) {
    int64_t bitsPerSecond = 0;
    std::string error;
    if (!ce::video::ParseBitrateString(config.bitrate, &bitsPerSecond, &error)) {
        DLL_Log("[ReplayBuffer] Configured bitrate '%s' is unusable for the buffer estimate (%s)", config.bitrate.c_str(),
                error.c_str());
        return 0;
    }
    return bitsPerSecond;
}

}  // namespace

VideoEncoderReplayState::~VideoEncoderReplayState() {
    {
        std::lock_guard<std::mutex> saveLock(saveMutex);
        if (saveThread.joinable()) {
            DLL_Log("[ReplayBuffer] Replay state destroyed while a clip save worker was still joining");
            saveThread.join();
        }
    }
    if (buffer)
        buffer->Reset();
}

VideoEncoderReplayState& EnsureReplayState(std::unique_ptr<VideoEncoderReplayState>& slot) {
    if (!slot)
        slot = std::make_unique<VideoEncoderReplayState>();
    return *slot;
}

bool IsReplayModeActive(const VideoEncoderReplayState* state) {
    return state != nullptr && state->enabled.load(std::memory_order_acquire);
}

bool PrepareReplayStreams(AVFormatContext* fmtCtx, int videoStreamIndex) {
    if (!fmtCtx || videoStreamIndex < 0 || static_cast<unsigned>(videoStreamIndex) >= fmtCtx->nb_streams) {
        DLL_Log("[ReplayBuffer] ERROR: Refusing a ring without a valid video stream index (%d of %u)",
                videoStreamIndex, fmtCtx ? fmtCtx->nb_streams : 0u);
        return false;
    }
    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        AVStream* current = fmtCtx->streams[i];
        if (!current || !current->codecpar) {
            DLL_Log("[ReplayBuffer] ERROR: Refusing a ring with an incomplete stream %u", i);
            return false;
        }
        if (current->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            // Microsecond video timeline: a saved clip is remuxed from these timestamps.
            current->time_base = {1, 1000000};
            continue;
        }
        const int sampleRate = current->codecpar->sample_rate > 0 ? current->codecpar->sample_rate : 48000;
        current->time_base = {1, sampleRate};
    }
    return true;
}

bool ConfigureReplayRing(VideoEncoderReplayState& state, const VideoConfig& config, AVFormatContext* fmtCtx,
                         int videoStreamIndex, uint32_t width, uint32_t height, uint32_t audioTrackCount) {
    if (!fmtCtx) {
        DLL_Log("[ReplayBuffer] ERROR: Cannot configure a ring without a format context");
        return false;
    }

    const ce::replay::Config& replayConfig = config.replayBuffer;
    ce::mux::ReplayBuffer::Config ringConfig;
    ringConfig.durationSeconds = replayConfig.durationSeconds;
    ringConfig.storage = replayConfig.storage;
    ringConfig.clearAfterSave = replayConfig.clearAfterSave;
    ringConfig.maxDiskBytes = ce::replay::ResolveMaxDiskBytes(replayConfig);

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    const bool haveMemory = GlobalMemoryStatusEx(&memory) != FALSE;
    ringConfig.maxMemoryBytes = ce::replay::ResolveMaxMemoryBytes(replayConfig, haveMemory ? memory.ullTotalPhys : 0,
                                                                  haveMemory ? memory.ullAvailPhys : 0);

    if (ringConfig.storage == ce::replay::StorageMode::kDisk) {
        // The only filesystem access replay mode has before a clip is saved.
        ringConfig.bufferDirectory = ResolveReplayBufferDirectory(replayConfig);
        if (!state.staleDiskBuffersCleaned) {
            state.staleDiskBuffersCleaned = true;
            const uint32_t removed = ce::mux::ReplayBuffer::CleanupStaleDiskBuffers(ringConfig.bufferDirectory);
            DLL_Log("[ReplayBuffer] Removed %u stale disk buffer file(s) from '%s'", removed,
                    ce::privacy::CollapsePathForLog(ringConfig.bufferDirectory.string()).c_str());
        }
    }

    auto ring = std::make_unique<ce::mux::ReplayBuffer>();
    if (!ring->Configure(ringConfig, fmtCtx, videoStreamIndex)) {
        DLL_Log("[ReplayBuffer] ERROR: Ring refused the configuration (storage=%s duration=%us directory='%s')",
                ce::replay::StorageModeToString(ringConfig.storage), ringConfig.durationSeconds,
                ce::privacy::CollapsePathForLog(ringConfig.bufferDirectory.string()).c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.buffer)
            state.buffer->Reset();
        state.buffer = std::move(ring);
    }

    const int64_t videoBitsPerSecond = ResolveReplayVideoBitsPerSecond(config);
    const uint32_t keyframeIntervalSeconds = static_cast<uint32_t>(
        std::max(ce::replay::ResolveReplayKeyframeIntervalSeconds(config.keyframeInterval), 1));
    const uint64_t estimatedBytes = ce::replay::EstimateBufferBytes(
        ringConfig.durationSeconds, videoBitsPerSecond, audioTrackCount, 320000, keyframeIntervalSeconds);
    const char* diskBudget = ringConfig.maxDiskBytes == 0 ? "auto (duration + free-space reserve)" : "explicit";
    DLL_Log(
        "[ReplayBuffer] Started storage=%s duration=%us geometry=%ux%u streams=%u keyframeInterval=%us "
        "estimated=%lluMB ramBudget=%lluMB diskBudget=%lluMB(%s) clearAfterSave=%d memoryProbe=%d",
        ce::replay::StorageModeToString(ringConfig.storage), ringConfig.durationSeconds, width, height,
        fmtCtx->nb_streams, keyframeIntervalSeconds, static_cast<unsigned long long>(estimatedBytes / (1024ULL * 1024ULL)),
        static_cast<unsigned long long>(ringConfig.maxMemoryBytes / (1024ULL * 1024ULL)),
        static_cast<unsigned long long>(ringConfig.maxDiskBytes / (1024ULL * 1024ULL)), diskBudget,
        ringConfig.clearAfterSave ? 1 : 0, haveMemory ? 1 : 0);
    return true;
}

bool PushReplayPacket(VideoEncoderReplayState& state, const AVPacket* packet) {
    if (!packet)
        return false;
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.buffer)
        return false;
    return state.buffer->PushPacket(packet);
}

void PublishReplayTelemetry(VideoEncoderReplayState& state, RecordingMemory& sharedMem, bool force) {
    const uint64_t nowMs = GetTickCount64();
    const uint64_t lastMs = state.lastTelemetryMs.load(std::memory_order_relaxed);
    if (!force && lastMs != 0 && nowMs - lastMs < kReplayTelemetryIntervalMs)
        return;
    state.lastTelemetryMs.store(nowMs, std::memory_order_relaxed);

    ce::mux::ReplayBuffer::Stats stats;
    bool haveStats = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.buffer) {
            stats = state.buffer->GetStats();
            haveStats = true;
        }
    }

    // A chunk write that fails only shortens the clips written from it, so it must never be silent. The
    // warning is edge-triggered and re-armed by a healthy pass, not repeated every 250 ms.
    if (haveStats) {
        if (stats.storageWriteError) {
            if (!state.storageWriteErrorLogged.exchange(true, std::memory_order_acq_rel)) {
                DLL_Log(
                    "[ReplayBuffer] WARNING: a disk buffer chunk write failed; saved clips may be shorter than the "
                    "requested duration and the disk budget can under-report usage");
            }
        } else {
            state.storageWriteErrorLogged.store(false, std::memory_order_release);
        }
    }

    auto publication = sharedMem.Publish();
    if (!publication)
        return;
    const int64_t bufferedUs = haveStats ? stats.bufferedDurationUs : 0;
    auto& runtime = publication->runtimeState;
    runtime.replayBufferedMs.store(ReplayBufferedMsFromUs(bufferedUs), std::memory_order_relaxed);
    runtime.replayBufferBytes.store(haveStats ? stats.bufferedBytes : 0, std::memory_order_relaxed);
    runtime.replayBufferTrimmedByCap.store(haveStats && (stats.trimmedByMemoryCap || stats.trimmedByDiskCap),
                                           std::memory_order_relaxed);
}

bool StartReplaySave(VideoEncoderReplayState& state, const VideoConfig& config, RecordingMemory& sharedMem) {
    if (!state.enabled.load(std::memory_order_acquire)) {
        DLL_Log("[ReplayBuffer] Clip save refused: replay buffer mode is not active");
        return false;
    }
    // Held for the whole save so two callers can never both pass the joinable check and assign over a
    // std::thread, and so JoinReplaySaveWorker never sees a half-assigned worker.
    std::lock_guard<std::mutex> saveLock(state.saveMutex);
    if (state.saveThread.joinable()) {
        if (state.saveInFlight.load(std::memory_order_acquire)) {
            DLL_Log("[ReplayBuffer] Clip save refused: the previous clip is still being written");
            return false;
        }
        // A completed worker is reclaimed here so at most one save is ever in flight.
        state.saveThread.join();
    }

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    bool taken = false;
    bool haveRing = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.buffer) {
            haveRing = true;
            taken = state.buffer->SnapshotForSave(snapshot);
        }
    }
    if (!haveRing || !taken || !snapshot) {
        DLL_Log("[ReplayBuffer] Clip save rejected: %s",
                haveRing ? "no keyframe spanning the requested duration is buffered yet" : "no ring is configured");
        PublishNotification(sharedMem, OverlayNotificationType::ReplayFailed, kReplayDegradedExpiryMs);
        return false;
    }

    PublishNotification(sharedMem, OverlayNotificationType::ReplaySaving, kReplaySavingExpiryMs);

    ce::mux::ReplayBuffer::SaveOptions options;
    const std::string& configuredDirectory =
        config.replayBuffer.outputDir.empty() ? config.outputDir : config.replayBuffer.outputDir;
    options.outputDirectory = ce::capture_output::ResolveCaptureDirectory(configuredDirectory,
                                                                         ce::capture_output::GetPackageDirectory());
    options.container = config.container.empty() ? "mkv" : config.container;
    options.activeProfile = config.activeProfile;
    options.fragmentedMp4 = config.fragmentedMp4;
    options.configuredFps = config.fps;
    options.useVfr = config.useVFR;
    DLL_Log("[ReplayBuffer] Saving clip to '%s' container=%s profile='%s'",
            ce::privacy::CollapsePathForLog(options.outputDirectory.string()).c_str(), options.container.c_str(),
            options.activeProfile.c_str());

    state.saveInFlight.store(true, std::memory_order_release);
    std::packaged_task<void()> saveTask([&state, &sharedMem, snapshot = std::move(snapshot), options]() mutable {
        ce::platform::NameCurrentThread("CE replay save");
        const ce::mux::ReplayBuffer::SaveResult result =
            ce::mux::ReplayBuffer::WriteSnapshotToFile(std::move(snapshot), options);
        RecordReplaySaveResult(state, sharedMem, result);
        state.saveInFlight.store(false, std::memory_order_release);
    });
    state.saveFinished = saveTask.get_future();
    state.saveThread = std::thread(WithInheritedLogRoute(std::move(saveTask)));
    return true;
}

bool ReadReplaySaveResult(VideoEncoderReplayState& state, uint32_t* outSeq, int32_t* outStatus,
                          uint32_t* outDegradedFlags, char* pathBuf, uint32_t pathCapacity) {
    std::lock_guard<std::mutex> lock(state.mutex);
    if (outSeq)
        *outSeq = state.lastResult.sequence;
    if (outStatus)
        *outStatus = state.lastResult.status;
    if (outDegradedFlags)
        *outDegradedFlags = state.lastResult.degradedFlags;
    if (pathBuf && pathCapacity > 0) {
        std::strncpy(pathBuf, state.lastResult.outputPath.c_str(), pathCapacity - 1);
        pathBuf[pathCapacity - 1] = '\0';
    }
    return state.lastResult.sequence != 0;
}

bool JoinReplaySaveWorker(VideoEncoderReplayState& state, uint64_t timeoutMs) {
    std::lock_guard<std::mutex> saveLock(state.saveMutex);
    if (!state.saveThread.joinable())
        return true;
    if (timeoutMs > 0 && state.saveFinished.valid() &&
        state.saveFinished.wait_for(std::chrono::milliseconds(timeoutMs)) != std::future_status::ready) {
        DLL_Log("[ReplayBuffer] WARN replay save worker still writing after %llums; it keeps its ring snapshot",
                static_cast<unsigned long long>(timeoutMs));
        return false;
    }
    state.saveThread.join();
    state.saveInFlight.store(false, std::memory_order_release);
    return true;
}

void ResetReplayRing(VideoEncoderReplayState& state, RecordingMemory& sharedMem) {
    const bool workerJoined = JoinReplaySaveWorker(state, kReplaySaveJoinTimeoutMs);
    const bool wasEnabled = state.enabled.load(std::memory_order_acquire);
    bool hadRing = false;
    bool freed = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.buffer) {
            hadRing = true;
            state.buffer->Reset();
            if (workerJoined) {
                state.buffer.reset();
                freed = true;
            }
        }
        state.lastTelemetryMs.store(0, std::memory_order_relaxed);
        state.storageWriteErrorLogged.store(false, std::memory_order_release);
    }
    // Also runs for a session that never used replay: publishing zeros there is pointless, and a session that
    // did use it must never leave a stale buffered window behind.
    if (hadRing || wasEnabled) {
        if (auto publication = sharedMem.Publish(); publication) {
            publication->runtimeState.replayBufferedMs.store(0, std::memory_order_release);
            publication->runtimeState.replayBufferBytes.store(0, std::memory_order_release);
            publication->runtimeState.replayBufferTrimmedByCap.store(false, std::memory_order_release);
        }
    }
    if (hadRing)
        DLL_Log("[ReplayBuffer] Ring reset (freed=%d saveWorkerJoined=%d)", freed ? 1 : 0, workerJoined ? 1 : 0);
}

}  // namespace ce::media

void VideoEncoder::SetReplayBufferMode(bool enabled) {
    ce::media::VideoEncoderReplayState& state = ce::media::EnsureReplayState(replayState);
    if (state.enabled.load(std::memory_order_acquire) == enabled)
        return;  // StartRecording re-applies the session's mode; only a change is a mode toggle
    // A live session owns its output path: diverting a recording into the ring would abandon its file, and
    // switching an active replay session off would leave the writer calling WriteInterleavedPacket without an
    // opened muxer. The mode is only changeable between sessions.
    if (fileOpened.load(std::memory_order_acquire) || recordingRequested.load(std::memory_order_acquire) ||
        writerRunning.load(std::memory_order_acquire)) {
        DLL_Log(
            "[ReplayBuffer] WARNING: refused to switch replay buffer mode to %s while a media session is live "
            "(fileOpened=%d recording=%d writer=%d); the mode takes effect on the next session",
            enabled ? "enabled" : "disabled", fileOpened.load(std::memory_order_relaxed) ? 1 : 0,
            recordingRequested.load(std::memory_order_relaxed) ? 1 : 0,
            writerRunning.load(std::memory_order_relaxed) ? 1 : 0);
        return;
    }
    state.enabled.store(enabled, std::memory_order_release);
    // Init has run for this encoder when its format context exists (the mode change is refused while a session is
    // live, so nothing can be opened here). Only then do savedConfig and liveOutput describe a real session.
    const bool configApplied = fmtCtx != nullptr;
    const int previousKeyframeInterval = configApplied ? savedConfig.keyframeInterval : 0;
    const bool previousLiveOutput = liveOutput;

    if (enabled) {
        // A replay buffer never streams: its output target is the ring, not the endpoint, and its clips need
        // periodic keyframes. Both overrides are remembered so leaving the mode restores what this config asked
        // for.
        if (configApplied) {
            if (!state.replayOverridesRecorded) {
                state.preReplayKeyframeInterval = savedConfig.keyframeInterval;
                state.preReplayLiveOutput = liveOutput;
                state.replayOverridesRecorded = true;
            }
            savedConfig.keyframeInterval =
                ce::replay::ResolveReplayKeyframeIntervalSeconds(savedConfig.keyframeInterval);
        }
        liveOutput = false;
        liveOutputFailed.store(false, std::memory_order_relaxed);
    } else {
        if (state.replayOverridesRecorded) {
            savedConfig.keyframeInterval = state.preReplayKeyframeInterval;
            state.replayOverridesRecorded = false;
        }
        liveOutput = state.preReplayLiveOutput;
        if (liveOutput)
            liveOutputFailed.store(false, std::memory_order_relaxed);
    }

    // MediaEngine_Init builds the encoder before the start command arrives and a start with an already-ready
    // engine does not run Init again, so nothing else would ever re-derive this session's GOP. Rebuild the idle
    // encoder from the updated config, which is what puts the new interval into codecCtx->gop_size and the
    // hardware encoder's own GOP options.
    const bool sessionSettingsChanged =
        liveOutput != previousLiveOutput || (configApplied && savedConfig.keyframeInterval != previousKeyframeInterval);
    bool reinitialized = false;
    if (sessionSettingsChanged && configApplied) {
        Stop();  // releases the un-opened contexts and the device; nothing is live
        initDone = false;
        codecOpenFailed = false;
        reinitialized = ReinitWithSavedConfig(width, height);
        if (!reinitialized) {
            DLL_Log("[ReplayBuffer] WARNING: re-initializing the idle encoder for replay mode %s failed",
                    enabled ? "enabled" : "disabled");
        }
    }
    DLL_Log("[ReplayBuffer] Mode %s (keyframeInterval=%d live=%d settingsChanged=%d reinitialized=%d)",
            enabled ? "enabled" : "disabled", configApplied ? savedConfig.keyframeInterval : 0, liveOutput ? 1 : 0,
            sessionSettingsChanged ? 1 : 0, reinitialized ? 1 : 0);
}

bool VideoEncoder::IsReplayBufferMode() const {
    return ce::media::IsReplayModeActive(replayState.get());
}

bool VideoEncoder::SaveReplay() {
    if (!replayState) {
        DLL_Log("[ReplayBuffer] Clip save refused: the encoder has no replay state");
        return false;
    }
    return ce::media::StartReplaySave(*replayState, savedConfig, pSharedMem);
}

bool VideoEncoder::GetReplaySaveResult(uint32_t* outSeq, int32_t* outStatus, uint32_t* outDegradedFlags,
                                       char* pathBuf, uint32_t pathCapacity) const {
    if (!replayState) {
        if (outSeq)
            *outSeq = 0;
        if (outStatus)
            *outStatus = 0;
        if (outDegradedFlags)
            *outDegradedFlags = 0;
        if (pathBuf && pathCapacity > 0)
            pathBuf[0] = '\0';
        return false;
    }
    return ce::media::ReadReplaySaveResult(*replayState, outSeq, outStatus, outDegradedFlags, pathBuf, pathCapacity);
}
