#include "mediaengine_internal.h"
#include "mediaengine_handles.h"
#include "submission_transaction.h"
#include "mediaengine/engine/av_log_open_capture.h"
#include "mediaengine/mux/recording_recovery.h"

#include <libavutil/log.h>
#include <cstring>

extern "C" {

// Process default sink (MediaEngine_SetLogCallback).
static std::atomic<LogCallback> g_LogCallback{nullptr};

#if defined(__GNUC__) || defined(__clang__)
void DLL_Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#endif

void DLL_Log(const char* fmt, ...) {
    const MediaEngineLogRoute route = CurrentMediaEngineLogRoute();
    LogCallback processCallback = g_LogCallback.load(std::memory_order_acquire);
    if (!route.callback && !processCallback)
        return;
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    if (route.callback)
        route.callback(route.context, buffer);
    else
        processCallback(buffer);
}

}  // extern "C"

namespace {

// Route libav* diagnostics into CaptureEngine's own log.
//
// Without this, every message libavformat/libavcodec/libavutil produces goes to the
// process's stderr, which a windowless CaptureEngine process discards: encoder rejections,
// muxer timestamp complaints and RTMP transport errors were all invisible in session logs,
// leaving only CE's own view of a failed recording. Nothing in the tree redirects stderr, so
// the callback is the only way to keep them.
//
// It also removes the reason the live path had to silence libav entirely. FFmpeg composes
// its diagnostics from the URL it was handed, and for a live stream that URL ends in the
// stream key, so the level was pinned to AV_LOG_QUIET for live output. Redacting here means
// the endpoint can never reach the log and the diagnostics can stay on.
void CaptureEngineAvLogCallback(void* avcl, int level, const char* fmt, va_list args) {
    if (level == AV_LOG_QUIET)
        return;
    const bool emitToLog = (level <= av_log_get_level());
    const bool captureOpenDebug =
        !emitToLog && level <= AV_LOG_DEBUG && ce::media::ScopedAvOpenDebugCapture::HasActiveCapture();
    if (!emitToLog && !captureOpenDebug)
        return;

    // Fixed stack buffer: this runs on the encode path and must not allocate.
    char line[1024];
    int printPrefix = 1;
    const int written = av_log_format_line2(avcl, level, fmt, args, line, static_cast<int>(sizeof(line)), &printPrefix);
    if (written <= 0)
        return;
    line[sizeof(line) - 1] = '\0';

    std::string message(line);
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r'))
        message.pop_back();
    if (message.empty())
        return;

    if (captureOpenDebug) {
        ce::media::ScopedAvOpenDebugCapture::TryRecordForCurrentThread(
            ce::privacy::RedactStreamEndpointsForLog(message));
        return;
    }

    // libav repeats identical messages per frame on a sustained fault; keep the first burst
    // and then sample, so one bad stream cannot flood a session log.
    static std::atomic<uint32_t> s_count{0};
    const uint32_t seen = s_count.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool boundedAacDiagnostic = fmt && std::strncmp(fmt, "AAC NMR ", 8) == 0;
    if (!boundedAacDiagnostic && seen > 200 && (seen % 500) != 0)
        return;

    DLL_Log("[ffmpeg] %s", ce::privacy::RedactStreamEndpointsForLog(message).c_str());
}

// Idempotent, and re-asserted on every call: the libav sink is process-global and
// another component may have replaced it since the first installation.
void InstallAvLogCallback() {
    av_log_set_callback(CaptureEngineAvLogCallback);
    static std::once_flag once;
    std::call_once(once, [] { DLL_Log("[Media] libav diagnostics routed into the session log (endpoints redacted)"); });
}

}  // namespace

extern "C" {

MEDIAENGINE_API void MediaEngine_SetLogCallback(LogCallback callback) {
    InstallAvLogCallback();
    g_LogCallback.store(callback, std::memory_order_release);
    DLL_Log("MediaEngine Logging Initialized");
}

MEDIAENGINE_API bool MediaEngine_GetBuildIdentity(ce::build_identity::Record* identity) {
    return ce::build_identity::Publish(identity);
}

MEDIAENGINE_API bool MediaEngine_Create(const MediaEngineCreateDesc* desc, MediaEngineHandle* out) {
    if (!out)
        return false;
    *out = 0;
    if (!desc || desc->structSize != sizeof(MediaEngineCreateDesc))
        return false;
    auto instance = std::make_unique<MediaEngineInstance>();
    instance->logRoute = MediaEngineLogRoute{desc->logCallback, desc->logContext};
    if (desc->roleHostPath)
        instance->roleHostPath = desc->roleHostPath;
    if (desc->latencyChannel)
        instance->audioBackend =
            ce::audio::CreateWasapiAudioBackend(ce::audio::AcceptRenderLatencyChannel(desc->latencyChannel));
    const MediaEngineHandle handle = RegisterMediaEngineInstance(std::move(instance));
    if (!handle)
        return false;
    *out = handle;
    return true;
}

MEDIAENGINE_API void MediaEngine_Destroy(MediaEngineHandle engine) {
    // Retiring first refuses new calls and waits for the ones in progress, so the teardown below runs alone.
    std::unique_ptr<MediaEngineInstance> instance = RetireMediaEngineInstance(engine);
    if (!instance) {
        DLL_Log("[MediaEngine] Destroy refused: handle 0x%llx is zero, unknown or already destroyed",
                static_cast<unsigned long long>(engine));
        return;
    }
    MediaEngineLogRouteScope route(instance->logRoute);
    std::lock_guard<std::recursive_mutex> apiLock(instance->apiMutex);
    if (instance->engine)
        instance->engine->StopRecording();
    instance->engine.reset();
    // The retained-reservoir converter holds a device reference, so ReleaseSharedDevice releases it first.
    instance->ReleaseSharedDevice();
}

MEDIAENGINE_API bool MediaEngine_Init(MediaEngineHandle engine, const AppConfig* config) {
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    DLL_Log("[Media] MediaEngine_Init Called. Version: %s (Built: %s)", GetCaptureVersion(), GetBuildTimestamp());
    // Before anything can touch avformat/avcodec, so no diagnostic is lost to stderr.
    InstallAvLogCallback();
    if (!instance.engine) {
        instance.engine = std::make_unique<MediaEngine>(instance);
    }
    if (instance.pendingAudioOnly) {
        instance.engine->SetAudioOnly(true);
        instance.pendingAudioOnly = false;
        DLL_Log("[Media] MediaEngine_Init: audio-only mode enabled");
    }
    if (instance.pendingReplayBuffer) {
        instance.engine->SetReplayBuffer(true);
        instance.pendingReplayBuffer = false;
        DLL_Log("[Media] MediaEngine_Init: replay buffer mode enabled");
    }
    // config is a pointer, pass it directly
    return instance.engine->Init(config);
}

MEDIAENGINE_API bool MediaEngine_StartRecording(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        return instance.engine->StartRecording();
    return false;
}

MEDIAENGINE_API void MediaEngine_ReloadConfig(MediaEngineHandle engine, const AppConfig* config) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        instance.engine->ReloadConfig(config);
}

MEDIAENGINE_API void MediaEngine_SetActiveScreenGrab(MediaEngineHandle engine, bool activeScreenGrab) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        instance.engine->SetActiveScreenGrab(activeScreenGrab);
}

MEDIAENGINE_API void MediaEngine_SetWgcStartupExtraDelayQpc(MediaEngineHandle engine, int64_t delayQpc) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        instance.engine->SetWgcStartupExtraDelayQpc(delayQpc);
}

MEDIAENGINE_API void MediaEngine_SetScreenGrabLatencyReductionQpc(MediaEngineHandle engine, int64_t reductionQpc) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        instance.engine->SetScreenGrabLatencyReductionQpc(reductionQpc);
}

MEDIAENGINE_API void MediaEngine_SetAudioOnly(MediaEngineHandle engine, bool audioOnly) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    instance.pendingAudioOnly = audioOnly;
    if (instance.engine)
        instance.engine->SetAudioOnly(audioOnly);
}

MEDIAENGINE_API void MediaEngine_SetReplayBuffer(MediaEngineHandle engine, bool replayBuffer) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    instance.pendingReplayBuffer = replayBuffer;
    if (instance.engine)
        instance.engine->SetReplayBuffer(replayBuffer);
}

MEDIAENGINE_API bool MediaEngine_SaveReplay(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return instance.engine ? instance.engine->SaveReplay() : false;
}

MEDIAENGINE_API bool MediaEngine_GetReplaySaveResult(MediaEngineHandle engine, uint32_t* outSeq, int32_t* outStatus,
                                                     uint32_t* outDegradedFlags, char* pathBuf,
                                                     uint32_t pathCapacity) {
    MediaEngineLease lease(engine);
    if (!lease) {
        // No pipeline: the no-pipeline result is an empty record, so a caller never reads a stale sequence.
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
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (!instance.engine) {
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
    return instance.engine->GetReplaySaveResult(outSeq, outStatus, outDegradedFlags, pathBuf, pathCapacity);
}

MEDIAENGINE_API bool MediaEngine_StopRecording(MediaEngineHandle engine, bool cancelUncommittedVideo) {
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return instance.engine ? instance.engine->StopRecording(cancelUncommittedVideo) : false;
}

// Recording-health bits for the last finalized output: kRecordingHealthFlagVideoDegraded
// and/or kRecordingHealthFlagAudioDegraded, 0 for a clean output.
MEDIAENGINE_API uint32_t MediaEngine_GetLastOutputDegradedFlags(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (!lease)
        return 0u;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return instance.engine ? instance.engine->GetLastOutputDegradedFlags() : 0u;
}

MEDIAENGINE_API uint32_t MediaEngine_GetLastOutputPath(MediaEngineHandle engine, char* buffer, uint32_t capacity) {
    MediaEngineLease lease(engine);
    if (!lease)
        return 0u;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return instance.engine ? instance.engine->CopyLastOutputPath(buffer, capacity) : 0u;
}

// Device work only, without apiMutex: the export owns its device and locks. The media main
// loop, which also handles the stop command, calls this once the producer let go.
MEDIAENGINE_API void MediaEngine_ReleaseEncoderTextures(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (lease)
        lease->encoderTextures.Release("host request");
}

MEDIAENGINE_API void MediaEngine_MeasureRenderEndpointLatencies(const char* const* devices, uint32_t deviceCount,
                                                                void* latencyChannel, double* outLatencyMs) {
    // Standalone WASAPI probe; intentionally NOT guarded by a pipeline (it can run before MediaEngine_Create).
    // The probe itself is fail-safe and logs all components.
    if (!devices || !outLatencyMs || deviceCount == 0)
        return;
    const std::vector<std::string> selectors(devices, devices + deviceCount);
    const std::vector<double> latencies =
        ce::audio::MeasureRenderEndpointLatencies(selectors, ce::audio::AcceptRenderLatencyChannel(latencyChannel));
    std::copy(latencies.begin(), latencies.end(), outLatencyMs);
}

MEDIAENGINE_API int MediaEngine_RecoverRecording(const wchar_t* stagingPath, wchar_t* outputPath,
                                                 uint32_t outputCapacity, int64_t* endUs, const volatile long* cancel,
                                                 MediaEngineLogFn logCallback, void* logContext,
                                                 MediaEngineRepairFn repairCallback, void* repairContext) {
    MediaEngineLogRouteScope route(MediaEngineLogRoute{logCallback, logContext});
    if (outputPath && outputCapacity > 0)
        outputPath[0] = L'\0';
    if (!stagingPath || !*stagingPath)
        return static_cast<int>(ce::media::RecoveryOutcome::kMissing);
    std::function<void()> repairing;
    if (repairCallback)
        repairing = [repairCallback, repairContext]() { repairCallback(repairContext); };
    const ce::media::RecoveryReport report =
        ce::media::RecoverInterruptedRecording(stagingPath, cancel, {}, {}, repairing);
    const std::wstring output = report.output.wstring();
    if (outputPath && outputCapacity > output.size()) {
        output.copy(outputPath, output.size());
        outputPath[output.size()] = L'\0';
    }
    if (endUs)
        *endUs = report.endUs;
    return static_cast<int>(report.outcome);
}

MEDIAENGINE_API bool MediaEngine_CanRepeatLastFrame(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine) {
        return instance.engine->CanRepeatLastFrame();
    }
    return false;
}

MEDIAENGINE_API void MediaEngine_ResetRepeatFrameCache(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine) {
        instance.engine->ResetRepeatFrameCache();
    }
}

MEDIAENGINE_API bool MediaEngine_PrepareFrameD3D11(MediaEngineHandle engine, void* texture, uint32_t width,
                                                   uint32_t height, bool isHDR) {
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine) {
        return instance.engine->PrepareFrameD3D11(texture, width, height, isHDR);
    }
    return false;
}

MEDIAENGINE_API ce::media::InjectVideoPreparation MediaEngine_PrepareInjectVideo(
    MediaEngineHandle engine, const VideoFrameSubmissionDesc* frame) {
    MediaEngineLease lease(engine);
    if (!lease || !frame)
        return ce::media::InjectVideoPreparation::Failed;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return instance.engine ? instance.engine->PrepareInjectVideo(*frame) : ce::media::InjectVideoPreparation::Failed;
}

MEDIAENGINE_API bool MediaEngine_SubmitFrameWithResultV1(MediaEngineHandle engine, const VideoFrameSubmissionDesc* desc,
                                                         ce::media::FrameSubmissionResultV1* result) {
    if (!desc)
        return false;
    return ce::media::detail::PublishSubmissionResult(result, [&] {
        MediaEngineLease lease(engine);
        if (!lease)
            return ce::media::UnacceptedSubmission(false);
        MediaEngineInstance& instance = *lease;
        std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
        return instance.engine ? instance.engine->SubmitInjectFrame(*desc) : ce::media::UnacceptedSubmission(false);
    });
}

MEDIAENGINE_API bool MediaEngine_SubmitFrameD3D11WithResultV1(MediaEngineHandle engine,
                                                              const D3D11FrameSubmissionDesc* desc,
                                                              ce::media::FrameSubmissionResultV1* result) {
    if (!desc)
        return false;
    return ce::media::detail::PublishSubmissionResult(result, [&] {
        MediaEngineLease lease(engine);
        if (!lease)
            return ce::media::UnacceptedSubmission(false);
        MediaEngineInstance& instance = *lease;
        std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
        return instance.engine ? instance.engine->SubmitD3D11Frame(*desc) : ce::media::UnacceptedSubmission(false);
    });
}

MEDIAENGINE_API bool MediaEngine_RepeatLastFrameWithResultV1(MediaEngineHandle engine, int64_t timestamp,
    int64_t timelineElapsedUs, const ce::cursor::CaptureState* cursorState,
    ce::media::FrameSubmissionResultV1* result) {
    return ce::media::detail::PublishSubmissionResult(result, [&] {
        MediaEngineLease lease(engine);
        if (!lease)
            return ce::media::UnacceptedSubmission(false, false);
        MediaEngineInstance& instance = *lease;
        std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
        return instance.engine ? instance.engine->SubmitRepeat(timestamp, timelineElapsedUs, cursorState)
                               : ce::media::UnacceptedSubmission(false, false);
    });
}

// Device work only, without apiMutex: a codec call stalled under it must not block the inject
// thread (joined by the stop path before it acknowledges) or the media main loop (which
// handles the stop command). The export owns its device and locks; the encoder opens it by handle.
MEDIAENGINE_API bool MediaEngine_CreateSharedCaptureTextures(MediaEngineHandle engine, uint32_t width, uint32_t height,
                                                             uint32_t format, SharedMemoryLayout* sharedMem) {
    MediaEngineLease lease(engine);
    if (!lease || !sharedMem)
        return false;
    const ce::media::EncoderTextureRequest request{width, height, format, sharedMem->GetLuidLowPart(),
                                                   sharedMem->GetLuidHighPart()};
    return lease->encoderTextures.Ensure(request, sharedMem);
}

// Lock-free on purpose: the inject and WGC capture threads sample these for their perf
// lines, and the stop path joins the inject thread before acknowledging the stop.
MEDIAENGINE_API int64_t MediaEngine_GetLastFrameEncodeTimeUs(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    return lease ? lease->lastVideoEncodeUs.load(std::memory_order_relaxed) : 0;
}

MEDIAENGINE_API void MediaEngine_SetSharedMem(MediaEngineHandle engine, void* pSharedMem, void* pShmem) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    // The lease pins the stable publication route, not the current codec call.
    // Retarget waits only for short state publications; no old writer can touch
    // the live mapping once this returns and the controller accepts the stop.
    const uint64_t generation = instance.recordingMemory.Retarget(
        static_cast<SharedMemoryLayout*>(pSharedMem), static_cast<ShmemBuffer*>(pShmem));
    if (generation != 0)
        DLL_Log("[RecordingMemory] Shared-state route committed generation=%llu bound=%d",
                static_cast<unsigned long long>(generation), pSharedMem ? 1 : 0);
}

MEDIAENGINE_API bool MediaEngine_DetachSharedMem(MediaEngineHandle engine, const void* live, void* detached) {
    MediaEngineLease lease(engine);
    if (!lease || !live || !detached || live == detached)
        return false;
    const uint64_t generation = lease->recordingMemory.Detach(
        *static_cast<const SharedMemoryLayout*>(live), *static_cast<SharedMemoryLayout*>(detached));
    if (generation != 0)
        DLL_Log("[RecordingMemory] Detached snapshot committed generation=%llu",
                static_cast<unsigned long long>(generation));
    return true;
}

MEDIAENGINE_API int64_t MediaEngine_GetLastFrameFenceWaitUs(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    return lease ? lease->lastVideoFenceWaitUs.load(std::memory_order_relaxed) : 0;
}

MEDIAENGINE_API void MediaEngine_SetOutputByteShare(MediaEngineHandle engine, double share) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    std::lock_guard<std::recursive_mutex> apiLock(lease->apiMutex);
    if (lease->engine)
        lease->engine->SetOutputByteShare(share);
}

MEDIAENGINE_API bool MediaEngine_GetMuxFlowSnapshotV1(MediaEngineHandle engine,
                                                      ce::media::MuxFlowSnapshotV1* snapshot) {
    if (!snapshot || snapshot->size != sizeof(ce::media::MuxFlowSnapshotV1)) {
        return false;
    }
    MediaEngineLease lease(engine);
    if (!lease) {
        *snapshot = ce::media::MuxFlowSnapshotV1{};
        return true;
    }
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    *snapshot = instance.engine ? instance.engine->GetMuxFlowSnapshot() : ce::media::MuxFlowSnapshotV1{};
    return true;
}

MEDIAENGINE_API bool MediaEngine_TakeInjectSourceReadToken(MediaEngineHandle engine, uint64_t* sequence) {
    if (!sequence)
        return false;
    *sequence = 0;
    MediaEngineLease lease(engine);
    if (!lease)
        return false;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return instance.engine && instance.engine->TakeInjectSourceReadToken(sequence);
}

MEDIAENGINE_API bool MediaEngine_IsInjectSourceReadComplete(MediaEngineHandle engine, uint64_t sequence) {
    // Lock-free: the lease is an atomic pin, and the sequencer is read without the API mutex.
    MediaEngineLease lease(engine);
    return lease && lease->injectSourceReads.IsComplete(sequence);
}

MEDIAENGINE_API void MediaEngine_SetInjectSourceReadWakeEvent(MediaEngineHandle engine, HANDLE event) {
    MediaEngineLease lease(engine);
    if (lease)
        lease->injectSourceReads.SetWakeEvent(event);
}

MEDIAENGINE_API bool MediaEngine_FinishInjectSourceReads(MediaEngineHandle engine, uint32_t timeoutMs) {
    MediaEngineLease lease(engine);
    if (!lease)
        return true;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    return !instance.engine || instance.engine->FinishInjectSourceReads(timeoutMs);
}

MEDIAENGINE_API int32_t MediaEngine_QueryInjectFrameCopyCompletion(MediaEngineHandle engine, uint64_t fenceHandle,
                                                                   uint64_t fenceValue, uint32_t sourcePid,
                                                                   uint32_t transportGeneration) {
    MediaEngineLease lease(engine);
    if (!lease)
        return -1;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine) {
        return instance.engine->QueryInjectFrameCopyCompletion(reinterpret_cast<HANDLE>(fenceHandle), fenceValue,
                                                               sourcePid, transportGeneration);
    }
    return -1;
}

MEDIAENGINE_API void MediaEngine_SetInjectTransportGeneration(MediaEngineHandle engine,
                                                              uint32_t transportGeneration) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine) {
        instance.engine->SetInjectTransportGeneration(transportGeneration);
    }
}

// The shared D3D11 device of the screen-grab path (MediaEngineInstance::GetSharedDevice). The
// encoder and the capture side use the same device so CopyResource works between them.
MEDIAENGINE_API ID3D11Device* MediaEngine_GetD3D11Device(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    return lease ? lease->GetSharedDevice() : nullptr;
}

MEDIAENGINE_API void MediaEngine_ReleaseSharedD3D11Device(MediaEngineHandle engine) {
    MediaEngineLease lease(engine);
    if (lease)
        lease->ReleaseSharedDevice();
}

// D3D11 Immediate Context Mutex
// Protects access to the immediate context shared between WGC thread and
// Encoder thread. The hold keeps the pipeline alive from Lock to Unlock, which the capture side calls on one thread.
MEDIAENGINE_API void MediaEngine_LockD3D11(MediaEngineHandle engine) {
    if (MediaEngineInstance* instance = HoldPipeline(engine))
        instance->d3d11Mutex.lock();
}

MEDIAENGINE_API void MediaEngine_UnlockD3D11(MediaEngineHandle engine) {
    MediaEngineInstance* instance = HeldPipeline(engine);
    if (!instance)
        return;
    instance->d3d11Mutex.unlock();
    ReleasePipelineHold(engine);
}

MEDIAENGINE_API void MediaEngine_SetSourcePrefers10Bit(MediaEngineHandle engine, bool prefer10Bit) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        instance.engine->SetSourcePrefers10BitHint(prefer10Bit);
}

// Suppress encoder-side cursor composition while the capture source's frames
// already contain the cursor (DXGI duplication reporting a software/composed
// cursor) so the recording does not show a double cursor. Toggled by the
// capture layer on hardware/software cursor-plane transitions.
MEDIAENGINE_API void MediaEngine_SetCursorCompositionSuppressed(MediaEngineHandle engine, bool suppressed) {
    MediaEngineLease lease(engine);
    if (!lease)
        return;
    MediaEngineInstance& instance = *lease;
    std::lock_guard<std::recursive_mutex> apiLock(instance.apiMutex);
    if (instance.engine)
        instance.engine->SetCursorCompositionSuppressedHint(suppressed);
}

}  // extern "C"
