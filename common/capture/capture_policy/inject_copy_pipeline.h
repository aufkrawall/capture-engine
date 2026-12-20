#pragma once

#include <stddef.h>
#include <stdint.h>
#include <algorithm>
#include <limits>

// Inject CFR copy-pipeline playout reserve and GPU copy-lag diagnostics.
//
// Under multi-frame generation (e.g. DLSS 4x/6x MFG at low base FPS), the game
// submits a whole burst of Presents on the CPU while NVIDIA's GPU/hardware
// pacer spaces out their completion over 20-30+ ms. Our PostSL capture copy
// runs on the swapchain queue right before Present, so its GPU fence completes
// 18-30 ms after Present even though the copy itself takes ~30 us. When that
// completion latency exceeds the audio-derived A/V content delay, every
// buffered frame sits inside ExtendInjectTailOverPendingCopies, leaving zero
// eligible candidates and producing repeat+skip stutter pairs.
//
// Sizing a fixed startup playout reserve before frame zero commits shifts both
// frame zero's timestamp (which anchors inject audio) and every subsequent CFR
// playout target by the same constant offset, so A/V sync stays unchanged while
// every live tick sees completed GPU copies.

namespace ce::capture_policy {

constexpr size_t kInjectCopyPipelineRetentionSafetyFrames = 3;

struct InjectCopyPipelineDelayInputs {
    int64_t avContentDelayQpc = 0;
    int64_t observedCopyWallLagQpc = 0;  // max observed (now - enqueueQpc) while GPU copy is pending
    int64_t observedVirtualLeadQpc = 0;  // max observed (timestamp - enqueueQpc) ahead of ingest
    int64_t sourceIntervalQpc = 0;
    int64_t outputIntervalQpc = 0;
    int64_t publicationIntervalQpc = 0;
    int64_t qpcFrequency = 0;
    size_t retentionCeilingFrames = 0;
    bool finalOutputPath = false;
};

struct InjectCopyPipelineDelayDecision {
    int64_t extraDelayQpc = 0;
    int64_t effectiveDelayQpc = 0;
    int64_t maxSafeTotalDelayQpc = 0;
    const char* reason = "none";
};

inline InjectCopyPipelineDelayDecision ComputeInjectCopyPipelineDelay(const InjectCopyPipelineDelayInputs& in) {
    InjectCopyPipelineDelayDecision out;
    const int64_t baseDelayQpc = std::max<int64_t>(0, in.avContentDelayQpc);
    out.effectiveDelayQpc = baseDelayQpc;
    out.maxSafeTotalDelayQpc = baseDelayQpc;
    if (in.qpcFrequency <= 0 || in.outputIntervalQpc <= 0) {
        return out;
    }

    const int64_t sourceStepQpc = in.sourceIntervalQpc > 0 ? in.sourceIntervalQpc : in.outputIntervalQpc;
    const int64_t copyLagEngageThresholdQpc = std::min(in.outputIntervalQpc / 2, in.qpcFrequency / 200);  // <= 5 ms
    const int64_t measuredCapQpc = (in.qpcFrequency * 60) / 1000;                                          // 60 ms
    const int64_t finalOutputFloorMinQpc = (in.qpcFrequency * 16) / 1000;                                  // 16 ms
    const int64_t finalOutputFloorMaxQpc = (in.qpcFrequency * 35) / 1000;                                  // 35 ms

    int64_t measuredTargetQpc = 0;
    if (in.observedCopyWallLagQpc >= copyLagEngageThresholdQpc) {
        // 1.5x measured startup copy lag plus one source step covers mid-recording GPU load growth
        // (e.g. 15-18 ms during warmup climbing to 25-30 ms under heavier scene load).
        const int64_t marginQpc = std::max(sourceStepQpc, in.outputIntervalQpc / 2);
        const int64_t scaledLagQpc = in.observedCopyWallLagQpc + (in.observedCopyWallLagQpc / 2);
        measuredTargetQpc = std::min(measuredCapQpc, scaledLagQpc + marginQpc);
    }

    int64_t finalOutputFloorQpc = 0;
    if (in.finalOutputPath) {
        const int64_t rawFloorQpc = std::max(std::max<int64_t>(0, in.observedVirtualLeadQpc),
                                             in.outputIntervalQpc * 2);
        finalOutputFloorQpc = std::clamp(rawFloorQpc, finalOutputFloorMinQpc, finalOutputFloorMaxQpc);
    }

    const int64_t desiredTotalQpc = std::max(baseDelayQpc, std::max(measuredTargetQpc, finalOutputFloorQpc));
    if (desiredTotalQpc <= baseDelayQpc) {
        out.reason = (measuredTargetQpc > 0 || finalOutputFloorQpc > 0) ? "av-delay-sufficient" : "none";
        return out;
    }

    if (in.retentionCeilingFrames <= kInjectCopyPipelineRetentionSafetyFrames) {
        out.reason = "capped-by-texture-pool";
        return out;
    }

    const size_t budgetFrames = in.retentionCeilingFrames - kInjectCopyPipelineRetentionSafetyFrames;
    const int64_t pubIntervalQpc =
        in.publicationIntervalQpc > 0 ? in.publicationIntervalQpc : std::max<int64_t>(1, in.outputIntervalQpc / 2);
    const int64_t arrivalIntervalQpc = std::max(sourceStepQpc, pubIntervalQpc);
    const int64_t maxSpanQpc =
        static_cast<int64_t>(budgetFrames) > std::numeric_limits<int64_t>::max() / arrivalIntervalQpc
            ? std::numeric_limits<int64_t>::max()
            : static_cast<int64_t>(budgetFrames) * arrivalIntervalQpc;
    const int64_t virtualLeadQpc = std::max<int64_t>(0, in.observedVirtualLeadQpc);
    const int64_t maxSafeTotalQpc =
        maxSpanQpc > virtualLeadQpc ? std::max(baseDelayQpc, maxSpanQpc - virtualLeadQpc) : baseDelayQpc;

    const int64_t appliedTotalQpc = std::min(desiredTotalQpc, maxSafeTotalQpc);
    out.maxSafeTotalDelayQpc = maxSafeTotalQpc;
    out.effectiveDelayQpc = appliedTotalQpc;
    out.extraDelayQpc = std::max<int64_t>(0, appliedTotalQpc - baseDelayQpc);
    if (appliedTotalQpc < desiredTotalQpc) {
        out.reason = "capped-by-texture-pool";
    } else if (measuredTargetQpc >= finalOutputFloorQpc) {
        out.reason = "measured-copy-lag";
    } else {
        out.reason = "final-output-floor";
    }
    return out;
}

// Tracks pending GPU copy completion lag and pending-tail starvation without
// extra GPU waits or allocations. Warmup observations inform startup delay
// sizing; live observations surface copy-queue pressure in periodic and
// stop-summary logs.
struct InjectCopyLagTracker {
    int64_t warmupMaxCopyWallQpc = 0;
    int64_t warmupMaxCopyTimestampLagQpc = 0;
    int64_t warmupMaxVirtualLeadQpc = 0;

    int64_t liveWindowMaxCopyWallQpc = 0;
    int64_t liveWindowMaxCopyTimestampLagQpc = 0;
    int64_t liveMaxCopyWallQpc = 0;
    int64_t liveMaxCopyTimestampLagQpc = 0;
    uint32_t livePendingTailStarvedWindow = 0;
    uint64_t livePendingTailStarvedTotal = 0;

    void ResetAll() {
        *this = {};
    }

    void ResetLiveWindow() {
        liveWindowMaxCopyWallQpc = 0;
        liveWindowMaxCopyTimestampLagQpc = 0;
        livePendingTailStarvedWindow = 0;
    }

    void ObserveFrameLead(int64_t frameTimestampQpc, int64_t frameEnqueueQpc, bool live) {
        if (frameTimestampQpc > 0 && frameEnqueueQpc > 0 && frameTimestampQpc > frameEnqueueQpc) {
            const int64_t leadQpc = frameTimestampQpc - frameEnqueueQpc;
            if (!live) {
                warmupMaxVirtualLeadQpc = std::max(warmupMaxVirtualLeadQpc, leadQpc);
            }
        }
    }

    void ObservePendingFrame(int64_t nowQpc, int64_t frameTimestampQpc, int64_t frameEnqueueQpc, bool live) {
        ObserveFrameLead(frameTimestampQpc, frameEnqueueQpc, live);
        if (nowQpc <= 0) {
            return;
        }
        if (frameEnqueueQpc > 0 && nowQpc > frameEnqueueQpc) {
            const int64_t wallLagQpc = nowQpc - frameEnqueueQpc;
            if (live) {
                liveWindowMaxCopyWallQpc = std::max(liveWindowMaxCopyWallQpc, wallLagQpc);
                liveMaxCopyWallQpc = std::max(liveMaxCopyWallQpc, wallLagQpc);
            } else {
                warmupMaxCopyWallQpc = std::max(warmupMaxCopyWallQpc, wallLagQpc);
            }
        }
        if (frameTimestampQpc > 0 && nowQpc > frameTimestampQpc) {
            const int64_t tsLagQpc = nowQpc - frameTimestampQpc;
            if (live) {
                liveWindowMaxCopyTimestampLagQpc = std::max(liveWindowMaxCopyTimestampLagQpc, tsLagQpc);
                liveMaxCopyTimestampLagQpc = std::max(liveMaxCopyTimestampLagQpc, tsLagQpc);
            } else {
                warmupMaxCopyTimestampLagQpc = std::max(warmupMaxCopyTimestampLagQpc, tsLagQpc);
            }
        }
    }

    void RecordPendingTailStarvation() {
        ++livePendingTailStarvedWindow;
        ++livePendingTailStarvedTotal;
    }
};

}  // namespace ce::capture_policy
