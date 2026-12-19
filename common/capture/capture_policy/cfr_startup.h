#pragma once

#include <stddef.h>
#include <stdint.h>
#include <algorithm>
#include <vector>

#include "common/capture/cfr_rational_grid.h"
#include "cfr_scheduling.h"

// Encoder capacity, inject CFR publication, and WGC startup reserve/timeline contracts.

namespace ce::capture_policy {

inline double GetEncoderSustainableOutputFps(double encodeMs) {
    if (encodeMs <= 0.0) {
        return 0.0;
    }

    return 1000.0 / encodeMs;
}

inline double GetInjectCfrServiceMsPerOutputTick(double cycleMs, uint32_t outputTicks) {
    if (cycleMs <= 0.0 || outputTicks == 0) {
        return 0.0;
    }

    return cycleMs / static_cast<double>(outputTicks);
}

// Position of the next immutable CFR output slot on the exact rational grid
// (see cfr_rational_grid.h): floor(liveTicksOutput * qpcFrequency / fps) after
// the live start, never liveTicksOutput * truncated interval.
inline int64_t GetNextCfrOutputQpc(int64_t liveStartQpc, uint64_t liveTicksOutput, int64_t qpcFrequency, int fps,
                                   int64_t fallbackQpc) {
    if (liveStartQpc <= 0) {
        return fallbackQpc;
    }

    return ce::cfr_grid::GetSlotQpc(liveStartQpc, liveTicksOutput, qpcFrequency, fps, fallbackQpc);
}

// The output slot a loop pass fills: which source frame it shows, which cursor and camera samples go
// with it, and which packet time it gets are all decided for this one time. A live CFR pass fills the
// next slot of the immutable grid, whatever the backend. The wake time is only the pass's alarm clock:
// after a stall it is rebased to now while the overdue slots are still owed, and a frame picked for it
// would be shown that much too early against the audio.
inline int64_t ResolveCfrSlotQpc(bool useVFR, bool recordingOutputLive, int64_t liveStartQpc,
                                 uint64_t liveTicksOutput, int64_t qpcFrequency, int fps, int64_t wakeQpc) {
    if (useVFR || !recordingOutputLive) {
        return wakeQpc;
    }
    return GetNextCfrOutputQpc(liveStartQpc, liveTicksOutput, qpcFrequency, fps, wakeQpc);
}

inline bool ShouldAdvanceWakeDeadlineForCfrCatchupTick(bool useScreenGrab, bool injectRecoveryActive) {
    // An overdue WGC/DXGI held-frame slot and an inject-recovery slot must not
    // postpone the next normal wake. Otherwise two outputs followed by a
    // two-tick wait can never repay wall-clock debt.
    return !useScreenGrab && !injectRecoveryActive;
}

inline bool GetInjectCfrRecoveryActive(bool wasActive, bool recordingOutputLive, bool useVFR,
                                       uint32_t outputShortfallTicks) {
    if (!recordingOutputLive || useVFR) {
        return false;
    }

    if (wasActive) {
        // Do not bounce between 17 and 18 ticks after a one-tick catch-up.
        // Keep the episode armed so later healthy service windows can finish it.
        return outputShortfallTicks > kInjectCfrRecoveryExitShortfallTicks;
    }

    return outputShortfallTicks >= kCfrShortfallForceCatchupThresholdTicks;
}

inline uint32_t GetInjectCfrCatchupTicksThisLoop(uint32_t outputShortfallTicks, bool recoveryActive,
                                                 bool encoderBottlenecked = false) {
    if (!recoveryActive || outputShortfallTicks <= kInjectCfrRecoveryExitShortfallTicks || encoderBottlenecked) {
        return 1u;
    }

    return 2u;
}

inline bool ShouldUseFreshInjectCatchup(bool useVFR, bool encoderBottlenecked, bool encoderActivelyTooSlow,
                                        size_t bufferedInjectFrames, size_t minBufferedInjectFrames,
                                        uint32_t outputShortfallTicks, bool recoveryActive) {
    if (useVFR || encoderBottlenecked || encoderActivelyTooSlow) {
        return false;
    }

    if (!recoveryActive || outputShortfallTicks <= kInjectCfrRecoveryExitShortfallTicks) {
        return false;
    }

    if (bufferedInjectFrames <= minBufferedInjectFrames) {
        return false;
    }

    return true;
}

inline bool IsInjectFrameFreshAfterLastEmission(int64_t frameTimestampQpc, int64_t lastEmittedSourceQpc) {
    return frameTimestampQpc > 0 && (lastEmittedSourceQpc <= 0 || frameTimestampQpc > lastEmittedSourceQpc);
}

inline bool ShouldAllowBgra8WgcFallback(bool explicitTenBitVideo, bool hdrCapture) {
    return !explicitTenBitVideo && !hdrCapture;
}

// Windows.Graphics.Capture has no R10G10B10A2 frame pool and answers E_INVALIDARG on every version so far. CE asks
// once per start in case a later Windows offers it, so this refusal is the normal route to FP16 and not a problem.
// Any other failure, and the same answer for a format WGC does offer, is one.
inline bool IsExpectedWgcPoolRefusal(bool tenBitSdrPool, long result) {
    constexpr long kInvalidArgument = static_cast<long>(0x80070057UL);
    return tenBitSdrPool && result == kInvalidArgument;
}

inline bool ShouldUseWgcCfrStartupSyncBarrier(bool useScreenGrab, bool useVfr, int64_t targetIntervalTicks) {
    return useScreenGrab && !useVfr && targetIntervalTicks > 0;
}

inline int64_t GetWgcCfrStartupPreLiveDelayTicks(int64_t targetIntervalTicks) {
    return targetIntervalTicks > 0 ? (targetIntervalTicks * 24) : 0;
}

inline uint32_t GetWgcFrameCountForDurationMs(uint32_t fps, uint32_t durationMs) {
    if (fps == 0 || durationMs == 0) {
        return 0;
    }
    const uint64_t frames = (static_cast<uint64_t>(fps) * static_cast<uint64_t>(durationMs) + 999ull) / 1000ull;
    return frames > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(frames);
}

inline bool ShouldAttemptWgcStartupSmoothnessBuffer(bool enabled, bool useVfr, bool avContentDelayActive,
                                                    int64_t targetIntervalTicks, uint32_t retainedExtraFrames) {
    return enabled && !useVfr && avContentDelayActive && targetIntervalTicks > 0 && retainedExtraFrames > 0;
}

inline int64_t GetWgcStartupSmoothnessTargetDelayQpc(uint32_t retainedExtraFrames, int64_t targetIntervalTicks,
                                                     uint32_t outputFps = 0, uint32_t maxSmoothnessMs = 0) {
    if (retainedExtraFrames == 0 || targetIntervalTicks <= 0) {
        return 0;
    }
    uint32_t targetFrames = retainedExtraFrames;
    const uint32_t configuredDelayFrames = GetWgcFrameCountForDurationMs(outputFps, maxSmoothnessMs);
    if (configuredDelayFrames > 0) {
        targetFrames = std::min(targetFrames, configuredDelayFrames);
    }
    const uint64_t targetDelay = static_cast<uint64_t>(targetFrames) * static_cast<uint64_t>(targetIntervalTicks);
    return targetDelay > static_cast<uint64_t>(INT64_MAX) ? INT64_MAX : static_cast<int64_t>(targetDelay);
}

inline int64_t GetWgcStartupReserveWaitBudgetQpc(int64_t startupContentDelayTargetQpc, int64_t targetIntervalTicks,
                                                 int64_t smoothnessTargetDelayQpc, bool smoothnessStartupAttempted,
                                                 int64_t qpcTicksPerSecond = 0) {
    if (startupContentDelayTargetQpc <= 0 || targetIntervalTicks <= 0) {
        return 0;
    }

    const auto saturatingAdd = [](int64_t lhs, int64_t rhs) -> int64_t {
        return lhs > INT64_MAX - rhs ? INT64_MAX : lhs + rhs;
    };
    const auto saturatingMul = [](int64_t lhs, int64_t rhs) -> int64_t {
        return rhs > 0 && lhs > INT64_MAX / rhs ? INT64_MAX : lhs * rhs;
    };

    const int64_t baseBudget = saturatingAdd(startupContentDelayTargetQpc, saturatingMul(targetIntervalTicks, 2));
    if (!smoothnessStartupAttempted || smoothnessTargetDelayQpc <= 0) {
        return baseBudget;
    }

    const int64_t smoothnessSlack = saturatingAdd(smoothnessTargetDelayQpc, saturatingMul(targetIntervalTicks, 4));
    const int64_t smoothnessBudget = saturatingAdd(startupContentDelayTargetQpc, smoothnessSlack);
    const int64_t computedBudget = std::max(baseBudget, smoothnessBudget);
    return qpcTicksPerSecond > 0 ? qpcTicksPerSecond : computedBudget;
}

inline int64_t SelectWgcStartupSmoothnessExtraDelayQpc(int64_t actualStartupDelayQpc, int64_t avContentDelayQpc,
                                                       int64_t smoothnessTargetDelayQpc) {
    if (actualStartupDelayQpc <= avContentDelayQpc || smoothnessTargetDelayQpc <= 0) {
        return 0;
    }

    return std::clamp<int64_t>(actualStartupDelayQpc - avContentDelayQpc, 0, smoothnessTargetDelayQpc);
}

// Resolve the FINAL locked WGC smoothness extra read-delay from the startup-barrier candidate.
//
// Root-cause guard for startup-timing-dependent WGC judder: when the startup reserve fill is
// UNDERFED (the buildable smoothness reservoir target is never reached because the source delivers
// at/below the CFR target -- the common case for WGC-capturing a VRR game whose frame delivery is
// bursty around the capture rate), the accidental buffer pile-up at the barrier must NOT become the
// permanent active read delay. The pile-up depth is non-deterministic (how bursty delivery happened
// to be during the sub-second startup wait), and a DEEPER accidental lock permanently starves the
// fresh-frame headroom that the repeat-rescue needs: the read target sits older than the source can
// sustainably keep buffered, so every micro-lull becomes a "too-new" hold and the holds cluster into
// multi-frame freezes for the WHOLE session. Two runs under identical conditions then randomly land
// smooth (shallow lock) or juddery (deep lock).
//
// In the underfed case, pin the extra delay to the measured jitter FLOOR (sized from real observed
// delivery/source jitter, not an accidental snapshot) whenever that is SHALLOWER than the pile-up.
// This is monotonically safe for smoothness: a shallower read delay only ADDS fresh-frame headroom,
// which is exactly what lets the rescue advance instead of clustering. It never INCREASES the delay
// (so it cannot introduce latency the pile-up did not already have), and it is sync-neutral because
// the extra delay is absorbed by the live-start schedule offset while audio stays anchored to the
// true content latency (avContentDelay), so the file's A/V offset is unchanged.
//
// The cap is gated on the source delivering AT/ABOVE the CFR target: that is the regime where a
// shallow read delay is unambiguously correct (the source has enough unique frames; the failure is
// purely lack of fresh-frame headroom for the rescue). When the source runs BELOW the CFR target
// (e.g. a GPU-bound VRR source whose WGC delivery drops into sub-target lulls), the deep reservoir is
// genuinely needed to absorb the lulls, so the pile-up is preserved and the cap does not apply.
//
// When the reservoir target WAS reached (not underfed), the source is below CFR, or no jitter floor is
// available, the validated pile-up behavior is returned unchanged.
inline int64_t ResolveWgcStartupSmoothnessActiveDelayQpc(int64_t pileupExtraDelayQpc, int64_t jitterFloorDelayQpc,
                                                         bool startupUnderfed, bool sourceAtOrAboveCfrTarget) {
    if (!startupUnderfed || !sourceAtOrAboveCfrTarget || jitterFloorDelayQpc <= 0) {
        return pileupExtraDelayQpc;
    }
    // Cap DOWN to the measured jitter floor; never increase a shallow pile-up.
    return std::min(pileupExtraDelayQpc, jitterFloorDelayQpc);
}

inline bool IsWgcStartupCandidateCadenceAtOrAboveCfrTarget(size_t candidateCount, int64_t candidateSpanQpc,
                                                           int64_t targetIntervalQpc) {
    // Startup min-window telemetry includes the pre-live settling gap and can therefore classify an
    // otherwise healthy VRR source differently from run to run. Use the candidates collected inside
    // the bounded reserve wait as a second, local cadence proof. Three frames avoid treating a single
    // coincidental pair as sustained cadence.
    if (candidateCount < 3 || candidateSpanQpc <= 0 || targetIntervalQpc <= 0) {
        return false;
    }

    const int64_t intervalCount = static_cast<int64_t>(candidateCount - 1);
    const int64_t averageIntervalQpc = candidateSpanQpc / intervalCount;
    const int64_t remainder = candidateSpanQpc % intervalCount;
    const int64_t roundedUpAverageIntervalQpc = averageIntervalQpc + (remainder != 0 ? 1 : 0);
    return roundedUpAverageIntervalQpc <= targetIntervalQpc;
}

inline int64_t GetWgcStartupBarrierQpc(int64_t nowQpc, int64_t targetIntervalTicks) {
    if (nowQpc <= 0 || targetIntervalTicks <= 0) {
        return nowQpc;
    }

    return nowQpc + targetIntervalTicks;
}

inline int64_t GetWgcStartupAudioAnchorQpc(int64_t videoFrameQpc, int64_t contentDelayQpc) {
    if (videoFrameQpc <= 0 || contentDelayQpc <= 0) {
        return videoFrameQpc;
    }
    if (videoFrameQpc > INT64_MAX - contentDelayQpc) {
        return videoFrameQpc;
    }
    return videoFrameQpc + contentDelayQpc;
}

struct CfrTimelineStartContract {
    int64_t videoOriginQpc = 0;
    int64_t liveQpc = 0;
    int64_t renderLoopbackLatencyQpc = 0;
    int64_t contentDelayQpc = 0;
    int64_t smoothnessReserveQpc = 0;
    int64_t audioAnchorQpc = 0;
    bool valid = false;
};

inline CfrTimelineStartContract BuildCfrTimelineStartContract(int64_t videoOriginQpc, int64_t liveQpc,
                                                              int64_t renderLoopbackLatencyQpc) {
    CfrTimelineStartContract contract;
    contract.videoOriginQpc = videoOriginQpc;
    contract.liveQpc = liveQpc;
    contract.renderLoopbackLatencyQpc = renderLoopbackLatencyQpc;
    if (videoOriginQpc <= 0 || liveQpc < videoOriginQpc || renderLoopbackLatencyQpc < 0 ||
        videoOriginQpc > INT64_MAX - renderLoopbackLatencyQpc) {
        return contract;
    }

    contract.contentDelayQpc = liveQpc - videoOriginQpc;
    if (contract.contentDelayQpc < renderLoopbackLatencyQpc) {
        return contract;
    }
    contract.smoothnessReserveQpc = contract.contentDelayQpc - renderLoopbackLatencyQpc;
    contract.audioAnchorQpc = videoOriginQpc + renderLoopbackLatencyQpc;
    contract.valid = true;
    return contract;
}

inline CfrTimelineStartContract BuildWallAnchoredCfrTimelineStartContract(int64_t liveQpc, int64_t contentDelayQpc,
                                                                          int64_t renderLoopbackLatencyQpc) {
    if (liveQpc <= 0 || contentDelayQpc < 0 || contentDelayQpc < renderLoopbackLatencyQpc ||
        liveQpc <= contentDelayQpc) {
        return {};
    }
    return BuildCfrTimelineStartContract(liveQpc - contentDelayQpc, liveQpc, renderLoopbackLatencyQpc);
}

inline CfrTimelineStartContract RebaseCfrTimelineStartContract(const CfrTimelineStartContract& contract,
                                                               int64_t videoOriginQpc) {
    if (!contract.valid || videoOriginQpc <= 0 || contract.contentDelayQpc < 0 ||
        videoOriginQpc > INT64_MAX - contract.contentDelayQpc) {
        return {};
    }
    return BuildCfrTimelineStartContract(videoOriginQpc, videoOriginQpc + contract.contentDelayQpc,
                                         contract.renderLoopbackLatencyQpc);
}

inline size_t SelectNearestMonotonicTimestampIndex(const int64_t* timestamps, size_t count, int64_t targetQpc) {
    if (!timestamps || count == 0) {
        return 0;
    }
    size_t bestIndex = 0;
    uint64_t bestDistance = UINT64_MAX;
    bool found = false;
    const auto signedDistance = [](int64_t left, int64_t right) {
        // Biasing the signed domain into unsigned order makes the distance exact even
        // across INT64_MIN/INT64_MAX, where ordinary signed subtraction would overflow.
        const uint64_t biasedLeft = static_cast<uint64_t>(left) ^ (uint64_t{1} << 63);
        const uint64_t biasedRight = static_cast<uint64_t>(right) ^ (uint64_t{1} << 63);
        return biasedLeft >= biasedRight ? biasedLeft - biasedRight : biasedRight - biasedLeft;
    };
    for (size_t i = 0; i < count; ++i) {
        if (timestamps[i] <= 0) {
            continue;
        }
        const uint64_t distance = signedDistance(timestamps[i], targetQpc);
        if (!found || distance < bestDistance || (distance == bestDistance && timestamps[i] > timestamps[bestIndex])) {
            bestIndex = i;
            bestDistance = distance;
            found = true;
        }
    }
    return bestIndex;
}

// Inject CFR frame zero. The producer publishes into the inject ring before media ingests, so warm-up
// starts on a backlog captured long before go-live: BioShock Infinite (20261019_173119) committed a frame
// zero 272 ms behind its content target, held it through the first encode, then superseded 12 frames on
// the first live tick. Frame zero is the eligible frame nearest the go-live content target, never newer
// than target + lead tolerance (an all-newer buffer takes its oldest frame: causal), and every older frame
// is discarded, since none can be emitted after frame zero. A candidate further than the freshness window
// behind the target means no frame near the target has arrived yet: the start waits (the discarded
// backlog's ring slots let the producer publish) until one does or the wait budget is spent.
struct InjectCfrStartFrameDecision {
    size_t index = 0;          // frame zero after discarding `discardBefore` older frames: always 0 then
    size_t discardBefore = 0;  // older frames to drop now, ready or not
    int64_t ageQpc = 0;        // target minus the candidate's timestamp (positive: behind the target)
    bool hasCandidate = false;
    bool fresh = false;
    bool ready = false;
};

inline InjectCfrStartFrameDecision DecideInjectCfrStartFrame(const int64_t* timestamps, size_t eligibleCount,
                                                             int64_t targetQpc, int64_t leadToleranceQpc,
                                                             int64_t freshnessWindowQpc, bool waitBudgetSpent) {
    InjectCfrStartFrameDecision decision;
    if (!timestamps || eligibleCount == 0 || targetQpc <= 0) {
        return decision;
    }
    const int64_t toleranceQpc = std::max<int64_t>(0, leadToleranceQpc);
    const int64_t latestEligibleQpc = targetQpc <= INT64_MAX - toleranceQpc ? targetQpc + toleranceQpc : INT64_MAX;
    size_t best = 0;
    uint64_t bestDistance = UINT64_MAX;
    bool found = false;
    for (size_t i = 0; i < eligibleCount; ++i) {
        if (timestamps[i] <= 0 || timestamps[i] > latestEligibleQpc) {
            continue;
        }
        const uint64_t distance = timestamps[i] >= targetQpc ? static_cast<uint64_t>(timestamps[i] - targetQpc)
                                                             : static_cast<uint64_t>(targetQpc - timestamps[i]);
        if (!found || distance < bestDistance || (distance == bestDistance && timestamps[i] > timestamps[best])) {
            best = i;
            bestDistance = distance;
            found = true;
        }
    }
    decision.hasCandidate = true;
    decision.discardBefore = found ? best : 0;
    decision.ageQpc = targetQpc - timestamps[decision.discardBefore];
    decision.fresh = decision.ageQpc <= std::max<int64_t>(0, freshnessWindowQpc);
    decision.ready = decision.fresh || waitBudgetSpent;
    return decision;
}

// Inject CFR live anchor. Frame zero is selected for the instant `selectionQpc` (its content target is
// that instant minus the content delay), so tick n belongs n intervals after it. Anchoring where frame
// zero's encode and the A/V start reset ended instead (5.6 ms later in 20261019_180734) put tick 1's
// target nearer the frame after next: one skipped frame. A commit more than one interval after the
// selection (a failed prewarm, a slow device) anchors one interval before the commit, so no live tick is
// overdue when the timeline starts: the delay costs content once, never a catch-up burst.
struct InjectCfrLiveAnchor {
    int64_t anchorQpc = 0;
    int64_t commitLatenessQpc = 0;  // commit minus selection
    bool atSelection = false;
};

inline InjectCfrLiveAnchor ResolveInjectCfrLiveAnchor(int64_t selectionQpc, int64_t commitQpc, int64_t intervalQpc) {
    InjectCfrLiveAnchor anchor;
    anchor.anchorQpc = commitQpc;
    if (selectionQpc <= 0 || commitQpc <= 0 || intervalQpc <= 0 || selectionQpc > commitQpc) {
        return anchor;
    }
    anchor.commitLatenessQpc = commitQpc - selectionQpc;
    anchor.atSelection = anchor.commitLatenessQpc <= intervalQpc;
    anchor.anchorQpc = anchor.atSelection ? selectionQpc : commitQpc - intervalQpc;
    return anchor;
}

// The content the live grid leaves out between frame zero and tick 1. Frame zero is meant for its selection instant; a grid
// anchored later shows everything after it that much newer. The sound must leave out exactly the same span, and only
// then: shifting it by how long the start took pulled it ahead of a video that had not moved. `selectionQpc` 0: unknown,
// the grid then starts at the commit and frame zero stands for its own time plus the content delay.
inline int64_t InjectCfrStartContentJumpQpc(int64_t frameQpc, int64_t contentDelayQpc, int64_t selectionQpc,
                                            int64_t commitQpc, int64_t intervalQpc) {
    if (frameQpc <= 0 || commitQpc <= 0)
        return 0;
    if (selectionQpc > 0)
        return std::max<int64_t>(
            0, ResolveInjectCfrLiveAnchor(selectionQpc, commitQpc, intervalQpc).anchorQpc - selectionQpc);
    return std::max<int64_t>(0, commitQpc - frameQpc - std::max<int64_t>(0, contentDelayQpc));
}

struct WgcStartupReserveSelection {
    size_t selectedIndex = 0;
    bool usedDelayReserve = false;
    int64_t targetSelectionQpc = 0;
    int64_t reserveSpanQpc = 0;
    int64_t selectedDelayQpc = 0;
};

inline WgcStartupReserveSelection SelectWgcStartupReserveCandidate(const int64_t* selectionQpcs, size_t count,
                                                                   int64_t contentDelayQpc,
                                                                   int64_t reserveToleranceQpc,
                                                                   uint32_t minimumNewerFrames = 0,
                                                                   int64_t maxExtraDelayQpc = INT64_MAX) {
    WgcStartupReserveSelection result{};
    if (!selectionQpcs || count == 0) {
        return result;
    }

    size_t earliestIndex = 0;
    size_t latestIndex = 0;
    for (size_t i = 1; i < count; ++i) {
        if (selectionQpcs[i] < selectionQpcs[earliestIndex]) {
            earliestIndex = i;
        }
        if (selectionQpcs[i] > selectionQpcs[latestIndex] ||
            (selectionQpcs[i] == selectionQpcs[latestIndex] && i > latestIndex)) {
            latestIndex = i;
        }
    }

    result.selectedIndex = latestIndex;
    const int64_t latestSelectionQpc = selectionQpcs[latestIndex];
    const int64_t earliestSelectionQpc = selectionQpcs[earliestIndex];
    result.reserveSpanQpc = latestSelectionQpc > earliestSelectionQpc ? (latestSelectionQpc - earliestSelectionQpc) : 0;
    if (contentDelayQpc <= 0 || count < 2 || latestSelectionQpc <= 0) {
        return result;
    }

    const int64_t toleranceQpc = std::max<int64_t>(0, reserveToleranceQpc);
    const int64_t requiredSpanQpc = contentDelayQpc > toleranceQpc ? (contentDelayQpc - toleranceQpc) : 0;
    if (result.reserveSpanQpc < requiredSpanQpc) {
        return result;
    }

    const int64_t targetSelectionQpc = latestSelectionQpc - contentDelayQpc;
    if (targetSelectionQpc <= 0) {
        return result;
    }
    result.targetSelectionQpc = targetSelectionQpc;

    // Nearest the target among the frames that leave at least contentDelay - tolerance
    // of newer reserve. A steady source keeps one phase against the target, so taking
    // the overall nearest and rejecting it when too young failed on every pass for
    // sources below the output rate (llm-wiki/log/archive-2026-W39h.md, 2026-09-27);
    // the next older frame is the frame sample-and-hold shows at the target anyway.
    const int64_t newestQualifyingQpc = targetSelectionQpc + toleranceQpc;
    size_t bestIndex = count;
    int64_t bestDistanceQpc = INT64_MAX;
    for (size_t i = 0; i < count; ++i) {
        if (i == latestIndex || selectionQpcs[i] <= 0 || selectionQpcs[i] > newestQualifyingQpc) {
            continue;
        }
        // With a frame-count requirement the caller supplies ascending timestamps.
        // At exactly CFR the nearest frame can leave one fewer than ceil(delay / interval)
        // newer frames forever; select the next older eligible frame instead.
        if (minimumNewerFrames > 0 && count - i - 1 < minimumNewerFrames) {
            continue;
        }
        // A count constraint may step back one output interval, but must not reach
        // behind a delivery hole just to accumulate enough frames.
        const int64_t extraDelayQpc = latestSelectionQpc - selectionQpcs[i] - contentDelayQpc;
        if (extraDelayQpc > std::max<int64_t>(0, maxExtraDelayQpc)) {
            continue;
        }
        const int64_t distanceQpc = selectionQpcs[i] > targetSelectionQpc ? (selectionQpcs[i] - targetSelectionQpc)
                                                                          : (targetSelectionQpc - selectionQpcs[i]);
        if (distanceQpc < bestDistanceQpc ||
            (distanceQpc == bestDistanceQpc && selectionQpcs[i] > selectionQpcs[bestIndex])) {
            bestDistanceQpc = distanceQpc;
            bestIndex = i;
        }
    }

    if (bestIndex < count) {
        result.selectedIndex = bestIndex;
        result.selectedDelayQpc = latestSelectionQpc - selectionQpcs[bestIndex];
        result.usedDelayReserve = true;
    }
    return result;
}

// Frames newer than the start selection the startup reserve wait asks for
// (selectionQpcs ascending). In output frames (delay / output interval) a source
// below the output rate never delivers them inside the delay, however long the
// wait runs: 329 ms holds 40 frames at 120 fps but ~28 of an 84 fps game, so the
// wait always spent its whole 1 s budget (logs/20261025_120518). Below the output
// rate the median candidate interval sets what the source does deliver; a hitch
// or delivery stall in the window is one long interval and leaves the median
// alone, so a window with a hole still waits. At or above the output rate the
// output count stays, which keeps the underfed-startup delay cap
// (ResolveWgcStartupSmoothnessActiveDelayQpc) exactly as validated.
inline uint32_t GetWgcStartupReserveLowWaterFrames(const int64_t* selectionQpcs, size_t count,
                                                   int64_t contentDelayQpc, uint32_t outputLowWaterFrames,
                                                   bool sourceAtOrAboveCfrTarget) {
    if (sourceAtOrAboveCfrTarget || !selectionQpcs || count < 3 || contentDelayQpc <= 0 || outputLowWaterFrames == 0) {
        return outputLowWaterFrames;
    }
    std::vector<int64_t> intervals;
    intervals.reserve(count - 1);
    for (size_t i = 1; i < count; ++i) {
        if (selectionQpcs[i - 1] > 0 && selectionQpcs[i] > selectionQpcs[i - 1]) {
            intervals.push_back(selectionQpcs[i] - selectionQpcs[i - 1]);
        }
    }
    if (intervals.size() < 2) {
        return outputLowWaterFrames;
    }
    const auto median = intervals.begin() + static_cast<std::ptrdiff_t>(intervals.size() / 2);
    std::nth_element(intervals.begin(), median, intervals.end());
    // One frame of slack: the selection sits up to an interval off its target.
    const int64_t sourceFrames = contentDelayQpc / *median;
    const int64_t deliverable = std::max<int64_t>(1, sourceFrames - 1);
    return static_cast<uint32_t>(std::min<int64_t>(outputLowWaterFrames, deliverable));
}

// Frames the startup reserve wait keeps buffered. Ingress refuses new frames once
// only the pool's reserved free slots are left, which is at the retained cap
// (DecideWgcIngressAdmission); a wait that trimmed only above the cap never
// trimmed, and ingress dropped the NEWEST frames while the wait kept old ones it
// discards at go-live anyway (logs/20261025_120518: 40 frames, a 440 ms hole,
// ~0.3 s of one held frame at the start of the video). The headroom is the
// ingress meter's burst allowance plus the frame in copy, which can arrive
// between two passes of the wait; a small pool keeps most slots for the reserve.
inline uint32_t GetWgcStartupWaitRetainedLimit(uint32_t retainedCap) {
    const uint32_t headroom = static_cast<uint32_t>(kWgcIngressBudgetCreditCapFrames) + 1u;
    return retainedCap - std::min(headroom, retainedCap / 4u);
}

inline bool IsWgcFramePastStartupBarrier(int64_t frameQpc, int64_t startupBarrierQpc) {
    return startupBarrierQpc <= 0 || (frameQpc > 0 && frameQpc >= startupBarrierQpc);
}

inline uint32_t GetWgcCfrProducerTargetFps(uint32_t /*outputFps*/) {
    // WGC MinUpdateInterval is a minimum gap between accepted compositor
    // updates, not a resampler. With periodic source rate S and finite limit P,
    // the idealized delivery rate is S / ceil(S / P). A 138 fps source limited
    // to 120 therefore becomes about 69 fps; a 160 fps source limited to 150
    // becomes about 80 fps. Since the source cadence is variable and is only
    // observable after this gate, no finite feedback target is universally
    // safe. CFR records at max producer rate and the timestamp-nearest scheduler
    // discards surplus history itself.
    return 0;
}

inline uint32_t EstimateWgcMinUpdateIntervalDeliveryFps(uint32_t sourceFps, uint32_t producerTargetFps) {
    if (sourceFps == 0 || producerTargetFps == 0 || producerTargetFps >= sourceFps) {
        return sourceFps;
    }
    const uint32_t acceptedEvery =
        static_cast<uint32_t>((static_cast<uint64_t>(sourceFps) + static_cast<uint64_t>(producerTargetFps) - 1ull) /
                              static_cast<uint64_t>(producerTargetFps));
    return sourceFps / acceptedEvery;
}

}  // namespace ce::capture_policy
