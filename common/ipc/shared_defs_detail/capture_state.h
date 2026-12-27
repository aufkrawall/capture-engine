#pragma once

#include <string_view>
#include <intrin.h>  // for _mm_pause
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>  // for memcpy in seqlock helpers
#include <type_traits>

#include "common/platform/build_identity.h"

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

#include "abi_constants_and_config.h"
#include "target_telemetry.h"

// CaptureState: the seqlock-published live capture/recording status block.

// Packing for CaptureState::inheritedRendererClaim. The renderer PID sits in
// the low half so that the single value 0 means "no claim published" for both
// halves at once, and a claim can be cleared with one store.
namespace ce::inherited_renderer {

inline constexpr uint64_t MakeClaim(uint32_t rendererPid, uint32_t clientPid) {
    return (static_cast<uint64_t>(clientPid) << 32) | static_cast<uint64_t>(rendererPid);
}

inline constexpr uint32_t RendererPid(uint64_t claim) {
    return static_cast<uint32_t>(claim & 0xFFFFFFFFull);
}

inline constexpr uint32_t ClientPid(uint64_t claim) {
    return static_cast<uint32_t>(claim >> 32);
}

}  // namespace ce::inherited_renderer

namespace ce::owned_publication {

inline constexpr uint64_t Make(uint32_t ownerPid, uint32_t payload) {
    return (static_cast<uint64_t>(ownerPid) << 32) | static_cast<uint64_t>(payload);
}

inline constexpr uint32_t OwnerPid(uint64_t publication) {
    return static_cast<uint32_t>(publication >> 32);
}

inline constexpr uint32_t Payload(uint64_t publication) {
    return static_cast<uint32_t>(publication & 0xFFFFFFFFull);
}

}  // namespace ce::owned_publication

namespace ce::vulkan_layer_claim {

inline constexpr uint64_t Make(uint32_t rendererPid, uint32_t clientPid) {
    return ce::inherited_renderer::MakeClaim(rendererPid, clientPid);
}

inline constexpr uint32_t RendererPid(uint64_t claim) {
    return ce::inherited_renderer::RendererPid(claim);
}

inline constexpr uint32_t ClientPid(uint64_t claim) {
    return ce::inherited_renderer::ClientPid(claim);
}

inline constexpr bool BelongsToProcess(uint64_t claim, uint32_t processPid) {
    return processPid != 0 && (RendererPid(claim) == processPid || ClientPid(claim) == processPid);
}

}  // namespace ce::vulkan_layer_claim

#pragma pack(push, 8)

struct alignas(8) CaptureState {
    std::atomic<int64_t> recordingStartTime{0};  // File-output / REC-indicator start time
    std::atomic<double> currentFPS{0.0};         // Atomic to prevent torn reads
    std::atomic<double> gameFPS{0.0};            // Atomic to prevent torn reads
    std::atomic<uint32_t> hostDroppedFrames{0};  // Atomic counter

    // Additional smoothness indicators (watertight tracking)
    std::atomic<uint32_t> duplicateFrames{0};  // Same frame re-encoded (no new frame available)
    std::atomic<uint32_t> lateFrames{0};       // Encode time exceeded frame budget

    std::atomic<uint32_t> encoderOverloadFlags{0};
    std::atomic<uint32_t> encoderSustainFpsX100{0};
    std::atomic<uint32_t> muxQueueBytes{0};
    std::atomic<uint32_t> muxQueuePackets{0};
    std::atomic<uint32_t> muxQueuePeakBytes{0};
    std::atomic<uint32_t> muxQueuePeakPackets{0};
    std::atomic<uint32_t> muxBackpressureCount{0};
    std::atomic<uint32_t> muxBackpressureWaitUs{0};
    std::atomic<uint32_t> muxBackpressureMaxWaitUs{0};

    std::atomic<uint32_t> capturePhase{static_cast<uint32_t>(CapturePipelinePhase::kIdle)};
    std::atomic<uint32_t> sourceFramesReceived{0};
    std::atomic<uint32_t> framesQueued{0};
    std::atomic<uint32_t> framesEncoded{0};
    std::atomic<uint32_t> liveFramesEncoded{0};
    std::atomic<uint32_t> drainFramesEncoded{0};
    std::atomic<uint32_t> invalidFrameMetadata{0};
    std::atomic<uint32_t> invalidSharedHandles{0};
    std::atomic<uint32_t> injectPacingDrops{0};
    std::atomic<uint32_t> injectCadenceDrops{0};
    std::atomic<uint32_t> injectTrimmedFrames{0};
    std::atomic<uint32_t> injectProducerCaptureLockDrops{0};
    std::atomic<uint32_t> injectProducerCpuLeaseBusyDrops{0};
    std::atomic<uint32_t> injectProducerGpuBusyDrops{0};
    std::atomic<uint32_t> injectProducerMetadataFullDrops{0};
    std::atomic<uint32_t> injectFrameReadySignals{0};
    std::atomic<uint32_t> injectPublicationToIngestAvgUs{0};
    std::atomic<uint32_t> injectPublicationToIngestMaxUs{0};
    std::atomic<uint32_t> encoderTimerWakeLateAvgUs{0};
    std::atomic<uint32_t> encoderTimerWakeLateMaxUs{0};
    std::atomic<uint32_t> deferredFrames{0};
    std::atomic<uint32_t> repeatedDeferredFrames{0};
    std::atomic<uint32_t> consecutiveDeferredFrames{0};
    std::atomic<uint32_t> maxConsecutiveDeferredFrames{0};
    std::atomic<uint32_t> duplicateFramesNoSource{0};
    std::atomic<uint32_t> duplicateFramesDeferred{0};
    std::atomic<uint32_t> duplicateFramesTimerRebase{0};
    std::atomic<uint32_t> duplicateFramesDrain{0};
    std::atomic<uint32_t> consecutiveDuplicateFrames{0};
    std::atomic<uint32_t> maxConsecutiveDuplicateFrames{0};
    std::atomic<uint32_t> frameIndexRegressions{0};
    std::atomic<uint32_t> textureReuseAnomalies{0};
    std::atomic<uint32_t> sourceTimestampRegressions{0};
    std::atomic<uint32_t> sourceTimestampStalls{0};
    std::atomic<uint32_t> timerRebases{0};
    std::atomic<uint32_t> bufferedInjectDepthPeak{0};
    std::atomic<uint32_t> encoderQueuePeakDepth{0};
    std::atomic<uint32_t> packetDurationClamps{0};
    std::atomic<uint32_t> negativePtsCount{0};
    std::atomic<uint32_t> nonMonotonicPtsCount{0};
    std::atomic<uint32_t> frameAgeAvgUs{0};
    std::atomic<uint32_t> frameAgeMaxUs{0};
    std::atomic<uint32_t> selectionErrorAvgUs{0};
    std::atomic<uint32_t> selectionErrorMaxUs{0};
    std::atomic<int32_t> selectionErrorSignedAvgUs{0};
    std::atomic<uint32_t> selectionEarlyMaxUs{0};
    std::atomic<uint32_t> selectionLateMaxUs{0};
    std::atomic<uint32_t> wgcSelectionErrorAvgUs{0};
    std::atomic<uint32_t> wgcSelectionErrorMaxUs{0};
    std::atomic<int32_t> wgcSelectionErrorSignedAvgUs{0};
    std::atomic<uint32_t> wgcSelectionEarlyMaxUs{0};
    std::atomic<uint32_t> wgcSelectionLateMaxUs{0};
    std::atomic<uint32_t> oldestBufferedFrameAgeUs{0};
    std::atomic<uint32_t> wgcSourceFrameIntervalAvgUs{0};
    std::atomic<uint32_t> wgcSourceFrameJitterAvgUs{0};
    std::atomic<uint32_t> wgcSourceFrameJitterMaxUs{0};
    std::atomic<uint32_t> wgcSourceToCopyLatencyAvgUs{0};
    std::atomic<uint32_t> wgcSourceToCopyLatencyMaxUs{0};
    std::atomic<uint32_t> wgcTargetFps{0};
    std::atomic<uint32_t> wgcDeliveredFramesPerSec{0};
    std::atomic<uint32_t> wgcDeliveredMin250Fps{0};
    std::atomic<uint32_t> wgcDeliveredMin500Fps{0};
    std::atomic<uint32_t> wgcInputMin250Fps{0};
    std::atomic<uint32_t> wgcInputMin500Fps{0};
    std::atomic<uint32_t> wgcAudioLeadExcessSamples{0};
    std::atomic<uint32_t> wgcQueueEmptyTickPermille{0};
    std::atomic<uint32_t> wgcBufferedAtTickAvgPermille{0};
    std::atomic<uint32_t> wgcBufferedAtTickMin{0};
    std::atomic<uint32_t> wgcStarvedTickCount{0};
    std::atomic<uint32_t> wgcSingleFrameTickCount{0};
    std::atomic<uint32_t> wgcCaptureHealthFlags{0};  // bit0=source-starved, bit1=scheduler-limited
    std::atomic<uint32_t> wgcCaptureHealthFps{0};    // recent WGC input min-250 FPS for source warnings
    std::atomic<uint32_t> encoderBottlenecked{0};    // 1 when encoder can't sustain target FPS
    // Recording-level capacity history. Unlike encoderOverloadFlags, the cause
    // and degradation bits remain latched until the next recording so recovery
    // cannot erase evidence that the immutable CFR timeline was damaged.
    std::atomic<uint32_t> recordingHealthFlags{0};
    std::atomic<uint32_t> recordingTimelineDebtMs{0};
    std::atomic<uint32_t> recordingPeakTimelineDebtMs{0};

    // Command flags (controller -> media process via shared memory)
    // Using std::atomic for proper cross-process visibility and memory ordering
    std::atomic<bool> cmdStartRecording{false};
    std::atomic<bool> cmdStopRecording{false};
    std::atomic<bool> ackRecordingStarted{false};
    std::atomic<bool> ackRecordingStopped{false};
    std::atomic<uint32_t> recordingFailureCode{static_cast<uint32_t>(RecordingFailureCode::None)};
    // Media -> controller: the media ended the live recording on its own (reason + live stamp,
    // common/capture/media_ended_recording.h). Not a failure: its finalization reports the output.
    std::atomic<uint64_t> mediaEndedRecording{0};

    // Media -> sensor service. This is deliberately separate from sourcePid_,
    // which remains hook-owned and continues to drive injection/config behavior.
    // A seqlock prevents a PID/LUID pair from being observed across retargets.
    std::atomic<uint32_t> screenGrabTargetSequence{0};
    std::atomic<uint32_t> screenGrabTargetPid{0};
    std::atomic<int32_t> screenGrabAdapterLuidLow{0};
    std::atomic<int32_t> screenGrabAdapterLuidHigh{0};
    std::atomic<uint32_t> screenGrabTargetActive{0};

    // Screenshot request/result protocol (host -> hook -> host). screenshotPath is
    // the request-owned .part path; the hook atomically publishes the matching
    // .ready payload before completing and signaling screenshotCompletionEventName.
    std::atomic<uint64_t> screenshotRequestId{0};
    std::atomic<uint64_t> screenshotCompletedRequestId{0};
    std::atomic<uint32_t> screenshotStatus{static_cast<uint32_t>(ScreenshotRequestStatus::Idle)};
    // The game the request is for. Only it, or the renderer that presents for it, may answer: another hooked game sees
    // the request as well.
    std::atomic<uint32_t> screenshotTargetPid{0};
    std::atomic<uint32_t> screenshotTargetAttachment{0};
    std::atomic<uint32_t> screenshotError{0};
    std::atomic<uint32_t> screenshotPayloadKind{static_cast<uint32_t>(ScreenshotPayloadKind::None)};
    char screenshotPath[512]{};
    char screenshotCompletionEventName[128]{};

    std::atomic<bool> captureRequested{false};       // Hooks should keep feeding frames (warmup + live recording)
    std::atomic<bool> isRecording{false};            // File output and REC overlay indicator are live
    std::atomic<bool> audioOnly{false};              // true = audio-only recording mode (no video)
    std::atomic<uint32_t> runtimeFlags{0};           // Cross-API coordination (overlay ownership, etc.)
    // Exact child PID whose inherited Vulkan eligibility was proven by the
    // layer, packed together with the profiled client PID the proof was made
    // against. The child hook accepts the renderer identity without broadening
    // the executable whitelist and leaves sourcePid_ owned by the profiled
    // parent.
    //
    // The client half is what scopes the claim to one process tree. A claim is
    // published once and cleared once, but only its own publisher can clear it,
    // so a renderer that is terminated without running its layer shutdown
    // leaves the slot set for the rest of the session. Without the client PID
    // every later game read that dead renderer as "somebody else owns the
    // process-local DLSS/Streamline overrides" and silently skipped its own
    // DLL redirect, preload, and indicator (Talos 20260829_220520: a stale
    // NvRemixBridge.exe claim made Talos load its bundled nvngx_dlssd 310.6
    // instead of the configured 310.7 override, and NGX CreateFeature then
    // dereferenced null). Both halves live in one 64-bit value so every reader
    // observes them as a single consistent pair.
    std::atomic<uint64_t> inheritedRendererClaim{0};
    // Vulkan ownership is also process-tree scoped. A resident or abruptly
    // terminated layer can leave shared memory behind, so a session-global
    // boolean is not evidence for the next unrelated game. Direct renderers
    // publish themselves in both halves; split renderers publish the child and
    // its profiled client. Present and overlay publications carry the renderer
    // PID too, making stale activity harmless even when publisher cleanup never
    // runs. The present tick is the low 32 bits of GetTickCount64; unsigned
    // subtraction preserves short recency windows across the 49-day wrap.
    std::atomic<uint64_t> vulkanLayerClaim{0};
    std::atomic<uint64_t> vulkanOverlayClaim{0};
    std::atomic<uint64_t> vulkanPresentThreadPublication{0};
    std::atomic<uint64_t> vulkanPresentPublication{0};
    static constexpr size_t kVulkanRendererClaims = 16;
    std::atomic<uint64_t> vulkanRendererClaims[kVulkanRendererClaims]{};

    // Transient overlay notification (host -> hook overlay)
    // notificationExpiry: GetTickCount64() value after which notification disappears (0 = none)
    // notificationType: OverlayNotificationType
    std::atomic<uint64_t> notificationExpiry{0};
    std::atomic<uint32_t> notificationType{0};

    // Replay Buffer live telemetry & async clip-save publication (media -> controller/overlays).
    // replaySaveSeq is a seqlock-protected publication counter (odd = write in progress, even = committed):
    // readers spin up to 4 times while odd or changed to read replaySaveStatus/degraded/path atomically.
    std::atomic<uint32_t> replayBufferedMs{0};
    // What the running session amounts to so far: the bytes written to a recording's file or sent to its stream, or the
    // bytes the replay buffer holds. Only the runtime's status reads it, no hook.
    std::atomic<uint64_t> sessionBytes{0};
    // What is wrong with the sound of the running recording (common/capture/recording_audio_warnings.h): media engine ->
    // the runtime's status, no hook.
    std::atomic<uint32_t> recordingAudioWarnings{0};
    // 1 once this recording found Windows' GPU scheduling stuck (mediaengine/video/gpu_turn_monitor.h), until the next
    // one starts: media engine -> the runtime's status, no hook.
    std::atomic<uint32_t> gpuSchedulingStuck{0};
    std::atomic<bool> replayBufferTrimmedByCap{false};
    std::atomic<uint32_t> replaySaveSeq{0};
    std::atomic<int32_t> replaySaveStatus{0};
    std::atomic<uint32_t> replaySaveDegradedFlags{0};
    char replaySavedPath[512]{};

    // Hook -> runtime status: the graphics API and the presented rate of the game the hook runs in. Every value is
    // tagged with its publisher's PID like the FG publication, so a game that exited without clearing it leaves
    // nothing the next one reads, and no value of one game is read for another. The rate carries the hook tick it
    // was measured at: a game that stopped presenting publishes nothing, and its last rate must not stay on screen.
    struct InjectTargetTelemetry {
        std::atomic<uint64_t> graphicsApi{0};   // payload: ce::target_telemetry::GraphicsApi
        std::atomic<uint64_t> presentRate{0};   // payload: frames per second x 1000
        std::atomic<uint64_t> presentRateTick{0};  // payload: low 32 bits of the tick the rate was measured at

        // A kNone API leaves the published one alone (a label that is not known yet is not evidence of none).
        void Publish(uint32_t publisherPid, ce::target_telemetry::GraphicsApi api, uint32_t fpsMilli, uint32_t tickMs) {
            if (publisherPid == 0)
                return;
            if (api != ce::target_telemetry::GraphicsApi::kNone) {
                graphicsApi.store(ce::owned_publication::Make(publisherPid, static_cast<uint32_t>(api)),
                                  std::memory_order_release);
            }
            presentRate.store(ce::owned_publication::Make(publisherPid, fpsMilli), std::memory_order_release);
            presentRateTick.store(ce::owned_publication::Make(publisherPid, tickMs), std::memory_order_release);
        }

        // `vulkanClaim` is CaptureState::vulkanLayerClaim: a split Vulkan renderer publishes under its own PID while
        // the runtime asks for the profiled client's, and the claim names that pair.
        ce::target_telemetry::Snapshot ReadForProcess(uint32_t processPid, uint64_t vulkanClaim,
                                                      uint32_t nowTickMs) const {
            const auto belongs = [&](uint64_t publication) {
                const uint32_t owner = ce::owned_publication::OwnerPid(publication);
                if (processPid == 0 || owner == 0)
                    return false;
                return owner == processPid ||
                       (ce::vulkan_layer_claim::BelongsToProcess(vulkanClaim, processPid) &&
                        (owner == ce::vulkan_layer_claim::RendererPid(vulkanClaim) ||
                         owner == ce::vulkan_layer_claim::ClientPid(vulkanClaim)));
            };
            ce::target_telemetry::Snapshot snapshot;
            const uint64_t api = graphicsApi.load(std::memory_order_acquire);
            if (belongs(api)) {
                snapshot.belongsToProcess = true;
                snapshot.graphicsApi = static_cast<ce::target_telemetry::GraphicsApi>(ce::owned_publication::Payload(api));
            }
            const uint64_t tick = presentRateTick.load(std::memory_order_acquire);
            const uint64_t rate = presentRate.load(std::memory_order_acquire);
            // Both halves must come from the same publisher: a rate and a tick of two games never pair up.
            if (belongs(rate) && ce::owned_publication::OwnerPid(rate) == ce::owned_publication::OwnerPid(tick)) {
                snapshot.belongsToProcess = true;
                // Signed, so a rate stamped a few milliseconds after the reader's clock was read is fresh, and
                // the difference stays right across the 32-bit tick's wrap.
                const int32_t age = static_cast<int32_t>(nowTickMs - ce::owned_publication::Payload(tick));
                if (age <= static_cast<int32_t>(ce::target_telemetry::kRateMaxAgeMs))
                    snapshot.fpsMilli = ce::owned_publication::Payload(rate);
            }
            return snapshot;
        }
    } injectTarget;

    bool HasRuntimeFlag(uint32_t flag) const {
        return (runtimeFlags.load(std::memory_order_acquire) & flag) != 0;
    }

    void RecordVulkanRendererClaim(uint32_t rendererPid, uint32_t clientPid) {
        if (rendererPid == 0 || clientPid == 0)
            return;
        const uint64_t value = ce::vulkan_layer_claim::Make(rendererPid, clientPid);
        for (auto& slot : vulkanRendererClaims) {
            uint64_t current = slot.load(std::memory_order_acquire);
            while (ce::vulkan_layer_claim::RendererPid(current) == rendererPid) {
                if (current == value || slot.compare_exchange_weak(current, value, std::memory_order_acq_rel))
                    return;
            }
        }
        for (auto& slot : vulkanRendererClaims) {
            uint64_t empty = 0;
            if (slot.compare_exchange_strong(empty, value, std::memory_order_acq_rel))
                return;
        }
    }

    void EraseVulkanRendererClaim(uint32_t rendererPid) {
        if (rendererPid == 0)
            return;
        for (auto& slot : vulkanRendererClaims) {
            uint64_t current = slot.load(std::memory_order_acquire);
            while (current != 0 && ce::vulkan_layer_claim::RendererPid(current) == rendererPid) {
                if (slot.compare_exchange_weak(current, 0, std::memory_order_acq_rel))
                    break;
            }
        }
    }

    uint64_t VulkanRendererClaimForClient(uint32_t clientPid) const {
        if (clientPid == 0)
            return 0;
        const uint64_t active = vulkanLayerClaim.load(std::memory_order_acquire);
        if (ce::vulkan_layer_claim::ClientPid(active) == clientPid &&
            ce::vulkan_layer_claim::RendererPid(active) != clientPid) {
            return active;
        }
        uint64_t selfClaim = ce::vulkan_layer_claim::ClientPid(active) == clientPid ? active : 0;
        for (const auto& slot : vulkanRendererClaims) {
            const uint64_t claim = slot.load(std::memory_order_acquire);
            if (claim != 0 && ce::vulkan_layer_claim::ClientPid(claim) == clientPid) {
                if (ce::vulkan_layer_claim::RendererPid(claim) != clientPid)
                    return claim;
                if (selfClaim == 0)
                    selfClaim = claim;
            }
        }
        return selfClaim;
    }

    uint64_t VulkanRendererClaimFor(uint32_t rendererPid, uint32_t clientPid) const {
        if (rendererPid != 0 && clientPid != 0 && IsVulkanRendererForClient(rendererPid, clientPid))
            return ce::vulkan_layer_claim::Make(rendererPid, clientPid);
        return VulkanRendererClaimForClient(clientPid);
    }

    bool IsVulkanRendererForClient(uint32_t rendererPid, uint32_t clientPid) const {
        if (rendererPid == 0 || clientPid == 0)
            return false;
        const uint64_t expected = ce::vulkan_layer_claim::Make(rendererPid, clientPid);
        if (vulkanLayerClaim.load(std::memory_order_acquire) == expected)
            return true;
        for (const auto& slot : vulkanRendererClaims) {
            if (slot.load(std::memory_order_acquire) == expected)
                return true;
        }
        return false;
    }

    bool IsVulkanSplitRenderer(uint32_t rendererPid) const {
        if (rendererPid == 0)
            return false;
        const uint64_t active = vulkanLayerClaim.load(std::memory_order_acquire);
        if (ce::vulkan_layer_claim::RendererPid(active) == rendererPid &&
            ce::vulkan_layer_claim::ClientPid(active) != rendererPid) {
            return true;
        }
        for (const auto& slot : vulkanRendererClaims) {
            const uint64_t claim = slot.load(std::memory_order_acquire);
            if (ce::vulkan_layer_claim::RendererPid(claim) == rendererPid &&
                ce::vulkan_layer_claim::ClientPid(claim) != rendererPid) {
                return true;
            }
        }
        return false;
    }

    uint64_t PublishVulkanLayerClaim(uint32_t rendererPid, uint32_t clientPid) {
        if (rendererPid == 0 || clientPid == 0)
            return 0;
        RecordVulkanRendererClaim(rendererPid, clientPid);
        return vulkanLayerClaim.exchange(ce::vulkan_layer_claim::Make(rendererPid, clientPid),
                                         std::memory_order_acq_rel);
    }

    bool IsVulkanLayerOwnedByProcess(uint32_t processPid) const {
        return ce::vulkan_layer_claim::BelongsToProcess(
            vulkanLayerClaim.load(std::memory_order_acquire), processPid);
    }

    uint64_t PublishVulkanPresent(uint32_t rendererPid, uint32_t threadId, uint64_t tickMs) {
        const uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        if (rendererPid == 0 || ce::vulkan_layer_claim::RendererPid(claim) != rendererPid)
            return 0;
        const uint64_t threadPublication = ce::owned_publication::Make(rendererPid, threadId);
        vulkanPresentThreadPublication.store(threadPublication, std::memory_order_release);
        vulkanPresentPublication.store(
            ce::owned_publication::Make(rendererPid, static_cast<uint32_t>(tickMs)),
            std::memory_order_release);
        return threadPublication;
    }

    void ClearVulkanPresentThread(uint64_t threadPublication) {
        if (threadPublication == 0)
            return;
        vulkanPresentThreadPublication.compare_exchange_strong(
            threadPublication, 0, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    bool IsVulkanPresentRecentForProcess(uint32_t processPid, uint64_t nowTickMs,
                                         uint32_t maxAgeMs) const {
        const uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        if (!ce::vulkan_layer_claim::BelongsToProcess(claim, processPid))
            return false;
        const uint64_t publication = vulkanPresentPublication.load(std::memory_order_acquire);
        if (vulkanLayerClaim.load(std::memory_order_acquire) != claim)
            return false;
        if (ce::owned_publication::OwnerPid(publication) != ce::vulkan_layer_claim::RendererPid(claim))
            return false;
        const uint32_t presentTick = ce::owned_publication::Payload(publication);
        return presentTick != 0 && static_cast<uint32_t>(nowTickMs) - presentTick <= maxAgeMs;
    }

    uint32_t GetVulkanPresentThreadForProcess(uint32_t processPid) const {
        const uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        if (!ce::vulkan_layer_claim::BelongsToProcess(claim, processPid))
            return 0;
        const uint64_t publication = vulkanPresentThreadPublication.load(std::memory_order_acquire);
        if (vulkanLayerClaim.load(std::memory_order_acquire) != claim)
            return 0;
        return ce::owned_publication::OwnerPid(publication) == ce::vulkan_layer_claim::RendererPid(claim)
                   ? ce::owned_publication::Payload(publication)
                   : 0;
    }

    bool SetVulkanOverlayActive(uint32_t rendererPid, bool active) {
        const uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        if (ce::vulkan_layer_claim::RendererPid(claim) != rendererPid)
            return false;
        if (active) {
            vulkanOverlayClaim.store(claim, std::memory_order_release);
            SetRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive, true);
            return true;
        }
        uint64_t expected = claim;
        if (!vulkanOverlayClaim.compare_exchange_strong(
                expected, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return false;
        }
        SetRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive, false);
        return true;
    }

    bool IsVulkanOverlayActiveForProcess(uint32_t processPid) const {
        const uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        if (!ce::vulkan_layer_claim::BelongsToProcess(claim, processPid) ||
            vulkanOverlayClaim.load(std::memory_order_acquire) != claim) {
            return false;
        }
        return vulkanLayerClaim.load(std::memory_order_acquire) == claim;
    }

    bool ReleaseVulkanLayerClaim(uint32_t rendererPid) {
        EraseVulkanRendererClaim(rendererPid);
        uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        while (claim != 0 && ce::vulkan_layer_claim::RendererPid(claim) == rendererPid) {
            uint64_t overlayClaim = claim;
            if (vulkanOverlayClaim.compare_exchange_strong(
                    overlayClaim, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                SetRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive, false);
            }
            if (vulkanLayerClaim.compare_exchange_weak(
                    claim, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    // Withdraws the claims of renderers that ended without their layer's shutdown.
    template <typename IsAlive>
    void RetireEndedRenderers(IsAlive&& isAlive) {
        const uint32_t layerRenderer =
            ce::vulkan_layer_claim::RendererPid(vulkanLayerClaim.load(std::memory_order_acquire));
        if (layerRenderer != 0 && !isAlive(layerRenderer))
            ReleaseVulkanLayerClaim(layerRenderer);
        for (auto& slot : vulkanRendererClaims) {
            uint64_t claim = slot.load(std::memory_order_acquire);
            if (claim == 0)
                continue;
            const uint32_t renderer = ce::vulkan_layer_claim::RendererPid(claim);
            const uint32_t client = ce::vulkan_layer_claim::ClientPid(claim);
            if ((renderer != 0 && !isAlive(renderer)) || (client != 0 && !isAlive(client)))
                slot.compare_exchange_strong(claim, 0, std::memory_order_acq_rel);
        }
        uint64_t inherited = inheritedRendererClaim.load(std::memory_order_acquire);
        const uint32_t inheritedRenderer = ce::inherited_renderer::RendererPid(inherited);
        if (inheritedRenderer != 0 && !isAlive(inheritedRenderer))
            inheritedRendererClaim.compare_exchange_strong(inherited, 0, std::memory_order_acq_rel);
    }

    // Takes back the claim of a live renderer after another game had it: a renderer claims with its first swapchain
    // only. The place is free, or somebody else has it although `clientPid` is the session's source.
    bool ReclaimVulkanLayer(uint32_t rendererPid, uint32_t clientPid, uint32_t sourcePid) {
        const uint64_t own = ce::vulkan_layer_claim::Make(rendererPid, clientPid);
        RecordVulkanRendererClaim(rendererPid, clientPid);
        uint64_t claim = vulkanLayerClaim.load(std::memory_order_acquire);
        return claim != own && rendererPid != 0 && clientPid != 0 && (claim == 0 || clientPid == sourcePid) &&
               vulkanLayerClaim.compare_exchange_strong(claim, own, std::memory_order_acq_rel);
    }

    // Asks the hook of `targetPid` for a screenshot. One request at a time: the caller has seen the last one end. The id
    // goes out last, with all it stands for in place. False when a text does not fit.
    bool PostScreenshotRequest(uint64_t requestId, uint32_t targetPid, std::string_view path,
                               std::string_view completionEvent, uint32_t targetAttachment = 0) {
        if (requestId == 0 || targetPid == 0 || path.size() >= sizeof(screenshotPath) ||
            completionEvent.size() >= sizeof(screenshotCompletionEventName)) {
            return false;
        }
        screenshotRequestId.store(0, std::memory_order_release);
        // A restarted controller numbers requests from one again.
        screenshotCompletedRequestId.store(0, std::memory_order_relaxed);
        memset(screenshotPath, 0, sizeof(screenshotPath));
        memcpy(screenshotPath, path.data(), path.size());
        memset(screenshotCompletionEventName, 0, sizeof(screenshotCompletionEventName));
        memcpy(screenshotCompletionEventName, completionEvent.data(), completionEvent.size());
        screenshotTargetPid.store(targetPid, std::memory_order_relaxed);
        screenshotTargetAttachment.store(targetAttachment, std::memory_order_relaxed);
        screenshotError.store(0, std::memory_order_relaxed);
        screenshotPayloadKind.store(static_cast<uint32_t>(ScreenshotPayloadKind::None), std::memory_order_relaxed);
        screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Pending), std::memory_order_release);
        screenshotRequestId.store(requestId, std::memory_order_release);
        return true;
    }

    // The request `pid` is to answer now; 0: none, or it is another game's. When `targetAttachment` is non-zero and
    // `currentSourceAttachment` is provided, rejects a process whose attachment changed (e.g. PID reuse).
    uint64_t ScreenshotRequestFor(uint32_t pid, uint32_t currentSourceAttachment = 0) const {
        const uint64_t request = screenshotRequestId.load(std::memory_order_acquire);
        const uint32_t target = screenshotTargetPid.load(std::memory_order_acquire);
        const uint32_t targetAttachment = screenshotTargetAttachment.load(std::memory_order_acquire);
        if (request == 0 || pid == 0 || target == 0 ||
            screenshotCompletedRequestId.load(std::memory_order_acquire) == request ||
            screenshotStatus.load(std::memory_order_acquire) !=
                static_cast<uint32_t>(ScreenshotRequestStatus::Pending)) {
            return 0;
        }
        if (targetAttachment != 0 && currentSourceAttachment != 0 && targetAttachment != currentSourceAttachment) {
            return 0;
        }
        return pid == target || IsVulkanRendererForClient(pid, target) ? request : 0;
    }

    // `pid` starts to answer `requestId`: the only one, and not one that has replaced it since.
    bool ClaimScreenshotRequest(uint32_t pid, uint64_t requestId, uint32_t currentSourceAttachment = 0) {
        uint32_t pending = static_cast<uint32_t>(ScreenshotRequestStatus::Pending);
        constexpr auto kWriting = static_cast<uint32_t>(ScreenshotRequestStatus::Writing);
        if (requestId == 0 || ScreenshotRequestFor(pid, currentSourceAttachment) != requestId ||
            !screenshotStatus.compare_exchange_strong(pending, kWriting, std::memory_order_acq_rel)) {
            return false;
        }
        if (screenshotRequestId.load(std::memory_order_acquire) == requestId)
            return true;
        uint32_t writing = kWriting;
        screenshotStatus.compare_exchange_strong(writing, static_cast<uint32_t>(ScreenshotRequestStatus::Pending),
                                                 std::memory_order_acq_rel);
        return false;
    }

    // Cancels a Pending screenshot request whose target no longer matches the active session source, returning true
    // when it transitioned Pending -> Failed (ERROR_CANCELLED). When provided, copies the completion event name so the
    // caller can wake the waiter immediately without polling.
    bool CancelPendingScreenshotIfNotFor(uint32_t activePid, uint32_t activeAttachment,
                                         char* eventNameOut = nullptr, size_t eventNameCap = 0) {
        const uint64_t request = screenshotRequestId.load(std::memory_order_acquire);
        if (request == 0)
            return false;
        const uint32_t target = screenshotTargetPid.load(std::memory_order_acquire);
        const uint32_t targetAttachment = screenshotTargetAttachment.load(std::memory_order_acquire);
        if (target != 0 && target == activePid && (targetAttachment == 0 || targetAttachment == activeAttachment))
            return false;
        uint32_t pending = static_cast<uint32_t>(ScreenshotRequestStatus::Pending);
        constexpr auto kFailed = static_cast<uint32_t>(ScreenshotRequestStatus::Failed);
        if (!screenshotStatus.compare_exchange_strong(pending, kFailed, std::memory_order_acq_rel))
            return false;
        if (screenshotRequestId.load(std::memory_order_acquire) != request) {
            uint32_t failed = kFailed;
            screenshotStatus.compare_exchange_strong(failed, pending, std::memory_order_acq_rel);
            return false;
        }
        if (eventNameOut && eventNameCap > 0) {
            std::strncpy(eventNameOut, screenshotCompletionEventName, eventNameCap - 1);
            eventNameOut[eventNameCap - 1] = '\0';
        }
        screenshotError.store(1223u, std::memory_order_relaxed);  // ERROR_CANCELLED
        screenshotPayloadKind.store(static_cast<uint32_t>(ScreenshotPayloadKind::None), std::memory_order_relaxed);
        screenshotCompletedRequestId.store(request, std::memory_order_release);
        screenshotRequestId.store(0, std::memory_order_release);
        return true;
    }

    // Withdraws the request meant for a game that has ended. The status leaves its waiting state last: until then
    // nobody makes another request. When provided, copies the completion event name so the caller can wake a waiter
    // that could not open a SYNCHRONIZE handle to the ended process.
    void WithdrawScreenshotRequestOf(uint32_t pid, char* eventNameOut = nullptr, size_t eventNameCap = 0) {
        uint64_t request = screenshotRequestId.load(std::memory_order_acquire);
        if (pid == 0 || request == 0 || screenshotTargetPid.load(std::memory_order_acquire) != pid)
            return;
        char localEvent[sizeof(screenshotCompletionEventName)]{};
        std::memcpy(localEvent, screenshotCompletionEventName, sizeof(localEvent));
        localEvent[sizeof(localEvent) - 1] = '\0';
        if (!screenshotRequestId.compare_exchange_strong(request, 0, std::memory_order_acq_rel))
            return;
        // The worker can finish just before exit. Its published result belongs to the waiting controller, even
        // when retirement is what wakes it. Only an unfinished request needs to leave Pending/Writing.
        if (screenshotCompletedRequestId.load(std::memory_order_acquire) != request)
            screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Idle), std::memory_order_release);
        if (eventNameOut && eventNameCap > 0) {
            std::strncpy(eventNameOut, localEvent, eventNameCap - 1);
            eventNameOut[eventNameCap - 1] = '\0';
        }
    }

    bool IsInjectVideoCaptureRequested() const {
        return captureRequested.load(std::memory_order_acquire) &&
               HasRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested);
    }

    RecordingStartIntent GetRecordingStartIntent() const {
        const uint32_t flags = runtimeFlags.load(std::memory_order_acquire);
        if ((flags & kCaptureRuntimeFlagRecordingStartPending) == 0) {
            return RecordingStartIntent::Idle;
        }
        if ((flags & kCaptureRuntimeFlagRecordingStartReplay) != 0) {
            return RecordingStartIntent::ReplayBuffer;
        }
        if ((flags & kCaptureRuntimeFlagRecordingStartStream) != 0) {
            return RecordingStartIntent::Streaming;
        }
        return (flags & kCaptureRuntimeFlagRecordingStartAudioOnly) != 0 ? RecordingStartIntent::AudioOnly
                                                                        : RecordingStartIntent::Video;
    }

    void SetRecordingStartIntent(RecordingStartIntent intent) {
        constexpr uint32_t intentMask = kCaptureRuntimeFlagRecordingStartPending |
                                        kCaptureRuntimeFlagRecordingStartAudioOnly |
                                        kCaptureRuntimeFlagRecordingStartReplay |
                                        kCaptureRuntimeFlagRecordingStartStream;
        uint32_t intentFlags = 0;
        if (intent != RecordingStartIntent::Idle) {
            intentFlags |= kCaptureRuntimeFlagRecordingStartPending;
            if (intent == RecordingStartIntent::AudioOnly) {
                intentFlags |= kCaptureRuntimeFlagRecordingStartAudioOnly;
            } else if (intent == RecordingStartIntent::ReplayBuffer) {
                intentFlags |= kCaptureRuntimeFlagRecordingStartReplay;
            } else if (intent == RecordingStartIntent::Streaming) {
                intentFlags |= kCaptureRuntimeFlagRecordingStartStream;
            }
        }

        uint32_t current = runtimeFlags.load(std::memory_order_acquire);
        for (;;) {
            const uint32_t desired = (current & ~intentMask) | intentFlags;
            if (runtimeFlags.compare_exchange_weak(current, desired, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
                return;
            }
        }
    }

    void PublishReplaySaveResult(int32_t status, uint32_t degradedFlags, const char* utf8Path) {
        replaySaveSeq.fetch_add(1, std::memory_order_acq_rel);
        replaySaveStatus.store(status, std::memory_order_relaxed);
        replaySaveDegradedFlags.store(degradedFlags, std::memory_order_relaxed);
        std::memset(replaySavedPath, 0, sizeof(replaySavedPath));
        if (utf8Path && utf8Path[0] != '\0') {
            std::strncpy(replaySavedPath, utf8Path, sizeof(replaySavedPath) - 1);
            replaySavedPath[sizeof(replaySavedPath) - 1] = '\0';
        }
        replaySaveSeq.fetch_add(1, std::memory_order_release);
    }

    bool ReadReplaySaveResult(uint32_t& outSeq, int32_t& outStatus, uint32_t& outDegradedFlags, char* outPath,
                              size_t outPathCap) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t before = replaySaveSeq.load(std::memory_order_acquire);
            if ((before & 1u) != 0)
                continue;
            const int32_t status = replaySaveStatus.load(std::memory_order_relaxed);
            const uint32_t degraded = replaySaveDegradedFlags.load(std::memory_order_relaxed);
            char tmp[sizeof(replaySavedPath)]{};
            std::memcpy(tmp, replaySavedPath, sizeof(tmp));
            tmp[sizeof(tmp) - 1] = '\0';
            const uint32_t after = replaySaveSeq.load(std::memory_order_acquire);
            if (before == after && (after & 1u) == 0) {
                outSeq = after;
                outStatus = status;
                outDegradedFlags = degraded;
                if (outPath && outPathCap > 0) {
                    std::strncpy(outPath, tmp, outPathCap - 1);
                    outPath[outPathCap - 1] = '\0';
                }
                return true;
            }
        }
        return false;
    }

    void SetRuntimeFlag(uint32_t flag, bool enabled) {
        if (enabled) {
            runtimeFlags.fetch_or(flag, std::memory_order_acq_rel);
        } else {
            runtimeFlags.fetch_and(~flag, std::memory_order_acq_rel);
        }
    }

    void PublishScreenGrabTarget(uint32_t processId, int32_t adapterLuidLow, int32_t adapterLuidHigh, bool active) {
        screenGrabTargetSequence.fetch_add(1, std::memory_order_acq_rel);
        screenGrabTargetPid.store(active ? processId : 0, std::memory_order_relaxed);
        screenGrabAdapterLuidLow.store(active ? adapterLuidLow : 0, std::memory_order_relaxed);
        screenGrabAdapterLuidHigh.store(active ? adapterLuidHigh : 0, std::memory_order_relaxed);
        screenGrabTargetActive.store(active ? 1u : 0u, std::memory_order_release);
        screenGrabTargetSequence.fetch_add(1, std::memory_order_release);
    }

    bool ReadScreenGrabTarget(ScreenGrabTargetSnapshot& snapshot) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t before = screenGrabTargetSequence.load(std::memory_order_acquire);
            if ((before & 1u) != 0)
                continue;
            ScreenGrabTargetSnapshot candidate;
            candidate.processId = screenGrabTargetPid.load(std::memory_order_relaxed);
            candidate.adapterLuidLow = screenGrabAdapterLuidLow.load(std::memory_order_relaxed);
            candidate.adapterLuidHigh = screenGrabAdapterLuidHigh.load(std::memory_order_relaxed);
            candidate.active = screenGrabTargetActive.load(std::memory_order_acquire) != 0;
            const uint32_t after = screenGrabTargetSequence.load(std::memory_order_acquire);
            if (before == after && (after & 1u) == 0) {
                snapshot = candidate;
                return true;
            }
        }
        return false;
    }
};

// Frame slot for ring buffer
// Note: valid flag is atomic for proper cross-process visibility

#pragma pack(pop)
