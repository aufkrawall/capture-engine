#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>

#include "common/ipc/display_timing_shared.h"
#include "common/ipc/shared_defs_detail/dlss_frame_generation_policy.h"

namespace ce::capture_policy {

// A burst of M generated+real outputs for one source frame spans (M - 1)
// intervals ahead of the burst's callbacks; one extra interval of slack covers
// boundary jitter without letting a stale clock run arbitrarily into the future.
inline constexpr int64_t kFinalOutputMaxVirtualLeadIntervals = kMaxDLSSFGMultiplier;

// Streamline can issue all Presents in one generated-output group in a short
// CPU burst even though the driver schedules those images on separate refresh
// intervals. This clock preserves output order and spreads the burst without
// sleeping or making the Present thread wait. Source-present boundaries refine
// the interval after each complete group.
//
// The clock measures the output interval and never derives it from the frame
// generation factor. A dynamic runtime changes its factor while the output rate
// holds, and the factor as read can be wrong outright: rescaling on each change
// (session 20261106_195839, W3 at 138 fps, false 2x/4x flips up to 67 times a
// second) moved the interval between 7.2 and 14.4 ms and recorded about 20
// repeats/s at >=30 flips/s, against about 2 at <=10. A fixed factor changed in a
// menu does move the output rate; the next source group or the measured
// presentation rate follows it.
struct FinalOutputTimelineState {
    std::atomic<int64_t> lastTimestampQpc{0};
    std::atomic<int64_t> estimatedIntervalQpc{0};
    std::atomic<int64_t> lastSourcePresentQpc{0};
    std::atomic<int64_t> sourceGroupAuthorityQpc{0};
    std::atomic<uint32_t> callbacksSinceSourcePresent{0};
    std::atomic<bool> sourceGroupIntervalValid{false};
    std::atomic<bool> captureEpochActive{false};
    std::atomic<uint64_t> sourceGroupExpiryCount{0};
    std::atomic<uint64_t> virtualLeadClampCount{0};
    // Outputs whose virtual timestamp would have preceded their own callback;
    // the window maximum is taken (exchanged to zero) by the periodic log.
    std::atomic<uint64_t> causalAnchorCount{0};
    std::atomic<int64_t> maxCausalAnchorQpc{0};
    // Peak positive virtual lead (timestamp minus callback) over the current log
    // window; exchanged to zero by the periodic log.
    std::atomic<int64_t> maxVirtualLeadQpc{0};
    // Burst-head arrival window: measures the wall-clock inter-output interval
    // across burst periods (ignoring intra-burst spacing and long stalls) so an
    // overestimated startup or lagging 1 s presentation-FPS estimate shrinks in
    // ~50 ms instead of clamping virtual lead for dozens of frames.
    std::atomic<int64_t> lastCallbackQpc{0};
    std::atomic<int64_t> arrivalWindowStartQpc{0};
    std::atomic<uint32_t> arrivalWindowCallbacks{0};
    std::atomic<int64_t> arrivalWindowMaxGapQpc{0};
    std::atomic<uint32_t> arrivalSubThresholdRun{0};
    std::atomic<int64_t> arrivalBurstHeadQpc{0};
    std::atomic<uint32_t> arrivalBurstCallbacks{0};
    std::atomic<int64_t> measuredArrivalIntervalQpc{0};
    std::atomic<int64_t> arrivalIntervalAuthorityQpc{0};
};

// Kept in the common policy layer so final-output producers can embed the
// state without pulling the hook logging/runtime declarations into public API
// headers. The hook-side capture-pacing helper aliases this exact type.
struct FinalOutputCadenceState {
    // Phase-advancing grid anchor (microseconds). The next frame is eligible at
    // lastCaptureUs + minSpacingUs; on acceptance the anchor advances by one
    // targetIntervalUs (clamped against stalls and bursts) instead of resetting
    // greedily to nowUs, which would halve rates slightly above publicationFps.
    std::atomic<int64_t> lastCaptureUs{0};
    std::atomic<uint64_t> pacedCaptureSkipCount{0};
    std::atomic<uint64_t> acceptedCaptureCount{0};

    void Reset() {
        lastCaptureUs.store(0, std::memory_order_release);
        pacedCaptureSkipCount.store(0, std::memory_order_release);
        acceptedCaptureCount.store(0, std::memory_order_release);
    }
};

struct CaptureCadenceStep {
    bool skip = false;
    int64_t nextAnchorUs = 0;
    int64_t untilUs = 0;
};

// Evaluate one frame arrival against the phase-advancing publication gate.
//
// A greedy min-spacing gate (`lastCaptureUs = nowUs` on accept) drops every
// second frame whenever the source interval sits just below `minSpacingUs`
// (for example 138.4 fps / 7225 us against a 120 fps gate with minSpacing
// 7292 us collapses to 69.3 fps and oscillates at 137.1 fps). Advancing the
// anchor by one targetIntervalUs preserves the fractional phase so the
// accepted stream stays near publicationFps across all higher source rates,
// while clamping against stalls (`>= 2 * targetIntervalUs`) and sudden bursts
// (`nowUs - targetIntervalUs / 2`).
inline CaptureCadenceStep EvaluateCaptureCadenceStep(int64_t previousAnchorUs, int64_t nowUs,
                                                     int64_t targetIntervalUs, int64_t minSpacingUs,
                                                     int64_t resetThresholdUs) {
    CaptureCadenceStep step;
    if (targetIntervalUs <= 0 || minSpacingUs <= 0) {
        step.nextAnchorUs = nowUs;
        return step;
    }

    // Rebase on first frame, real backwards clock jump (> 1 target interval;
    // an early arrival inside earlySlackUs can legitimately place the anchor
    // slightly ahead of nowUs without being a rollback), or a long stall.
    const bool realRollback = previousAnchorUs > 0 && nowUs < previousAnchorUs - targetIntervalUs;
    const bool longStall = previousAnchorUs > 0 && nowUs > previousAnchorUs &&
                           (nowUs - previousAnchorUs) > resetThresholdUs;
    if (previousAnchorUs == 0 || realRollback || longStall) {
        step.nextAnchorUs = nowUs;
        return step;
    }

    const int64_t elapsedUs = nowUs - previousAnchorUs;
    if (elapsedUs < minSpacingUs) {
        step.skip = true;
        step.nextAnchorUs = previousAnchorUs;
        step.untilUs = minSpacingUs - elapsedUs;
        return step;
    }

    if (elapsedUs >= targetIntervalUs * 2) {
        step.nextAnchorUs = nowUs;
        return step;
    }

    const int64_t gridAdvanceUs = previousAnchorUs + targetIntervalUs;
    const int64_t burstFloorUs = nowUs - (targetIntervalUs / 2);
    step.nextAnchorUs = std::max(gridAdvanceUs, burstFloorUs);
    return step;
}

inline void ResetFinalOutputTimelineClock(FinalOutputTimelineState& state) {
    state.lastTimestampQpc.store(0, std::memory_order_release);
    state.estimatedIntervalQpc.store(0, std::memory_order_release);
    state.lastSourcePresentQpc.store(0, std::memory_order_release);
    state.sourceGroupAuthorityQpc.store(0, std::memory_order_release);
    state.callbacksSinceSourcePresent.store(0, std::memory_order_release);
    state.sourceGroupIntervalValid.store(false, std::memory_order_release);
    state.sourceGroupExpiryCount.store(0, std::memory_order_release);
    state.virtualLeadClampCount.store(0, std::memory_order_release);
    state.causalAnchorCount.store(0, std::memory_order_release);
    state.maxCausalAnchorQpc.store(0, std::memory_order_release);
    state.maxVirtualLeadQpc.store(0, std::memory_order_release);
    state.lastCallbackQpc.store(0, std::memory_order_release);
    state.arrivalWindowStartQpc.store(0, std::memory_order_release);
    state.arrivalWindowCallbacks.store(0, std::memory_order_release);
    state.arrivalWindowMaxGapQpc.store(0, std::memory_order_release);
    state.arrivalSubThresholdRun.store(0, std::memory_order_release);
    state.arrivalBurstHeadQpc.store(0, std::memory_order_release);
    state.arrivalBurstCallbacks.store(0, std::memory_order_release);
    state.measuredArrivalIntervalQpc.store(0, std::memory_order_release);
    state.arrivalIntervalAuthorityQpc.store(0, std::memory_order_release);
}

inline void ResetFinalOutputTimeline(FinalOutputTimelineState& state) {
    ResetFinalOutputTimelineClock(state);
    state.captureEpochActive.store(false, std::memory_order_release);
}

// Final-output callbacks also service the visible overlay while recording is
// idle. Never carry that idle clock phase into a later recording: a stale
// source-group estimate can otherwise place the first captured frame far in the
// future before media has any opportunity to calibrate it against display ETW.
inline bool UpdateFinalOutputCaptureEpoch(FinalOutputTimelineState& state, bool captureActive) {
    const bool wasActive = state.captureEpochActive.exchange(captureActive, std::memory_order_acq_rel);
    if (!captureActive || wasActive)
        return false;

    ResetFinalOutputTimelineClock(state);
    state.captureEpochActive.store(true, std::memory_order_release);
    return true;
}

// VkSetPresentConfigNV is carried only on the first call of a metered batch,
// but its configuration applies to the next numFramesPerBatch Present calls.
// Consume that batch with one atomic cursor so every actual WSI output remains
// identifiable even when shared Streamline state is temporarily unavailable.
inline bool ConsumeFinalOutputMeteredBatchPresent(std::atomic<uint32_t>& remainingPresents,
                                                  uint32_t newBatchSize) {
    if (newBatchSize >= 2)
        remainingPresents.store(newBatchSize, std::memory_order_release);

    uint32_t remaining = remainingPresents.load(std::memory_order_acquire);
    while (remaining != 0) {
        if (remainingPresents.compare_exchange_weak(remaining, remaining - 1,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

inline int64_t FinalOutputIntervalFromFps(int64_t qpcFrequency, float outputFps) {
    if (qpcFrequency <= 0 || outputFps < 10.0f || outputFps > 1000.0f)
        return 0;
    return std::max<int64_t>(1, std::llround(static_cast<double>(qpcFrequency) /
                                             static_cast<double>(outputFps)));
}

inline void RefineFinalOutputInterval(FinalOutputTimelineState& state, int64_t sampleIntervalQpc,
                                      int64_t qpcFrequency, uint32_t oldWeight) {
    if (sampleIntervalQpc <= 0 || qpcFrequency <= 0 || sampleIntervalQpc < qpcFrequency / 1000 ||
        sampleIntervalQpc > qpcFrequency / 10) {
        return;
    }

    int64_t previous = state.estimatedIntervalQpc.load(std::memory_order_acquire);
    for (;;) {
        int64_t refined = sampleIntervalQpc;
        if (previous > 0 && sampleIntervalQpc >= previous / 2 && sampleIntervalQpc <= previous * 2) {
            refined = (previous * static_cast<int64_t>(oldWeight) + sampleIntervalQpc) /
                      static_cast<int64_t>(oldWeight + 1);
        }
        if (state.estimatedIntervalQpc.compare_exchange_weak(previous, refined, std::memory_order_acq_rel,
                                                             std::memory_order_acquire)) {
            return;
        }
    }
}

inline void ObserveFinalOutputCallbackArrival(FinalOutputTimelineState& state, int64_t callbackQpc,
                                              int64_t qpcFrequency) {
    if (callbackQpc <= 0 || qpcFrequency <= 0) {
        return;
    }
    const int64_t previousCallbackQpc = state.lastCallbackQpc.exchange(callbackQpc, std::memory_order_acq_rel);
    const int64_t maxGapQpc = std::max<int64_t>(1, qpcFrequency / 6);  // ~167 ms stall boundary
    if (previousCallbackQpc <= 0 || callbackQpc < previousCallbackQpc ||
        (callbackQpc - previousCallbackQpc) > maxGapQpc) {
        state.arrivalWindowStartQpc.store(callbackQpc, std::memory_order_release);
        state.arrivalWindowCallbacks.store(0, std::memory_order_release);
        state.arrivalWindowMaxGapQpc.store(0, std::memory_order_release);
        state.arrivalSubThresholdRun.store(0, std::memory_order_release);
        state.arrivalBurstHeadQpc.store(callbackQpc, std::memory_order_release);
        state.arrivalBurstCallbacks.store(0, std::memory_order_release);
        state.measuredArrivalIntervalQpc.store(0, std::memory_order_release);
        state.arrivalIntervalAuthorityQpc.store(0, std::memory_order_release);
        return;
    }

    const int64_t gapQpc = callbackQpc - previousCallbackQpc;
    const uint32_t callbacks = state.arrivalWindowCallbacks.fetch_add(1, std::memory_order_acq_rel) + 1;
    const uint32_t burstCallbacks = state.arrivalBurstCallbacks.fetch_add(1, std::memory_order_acq_rel) + 1;
    int64_t windowMaxGapQpc = state.arrivalWindowMaxGapQpc.load(std::memory_order_acquire);
    while (gapQpc > windowMaxGapQpc &&
           !state.arrivalWindowMaxGapQpc.compare_exchange_weak(windowMaxGapQpc, gapQpc,
                                                               std::memory_order_acq_rel,
                                                               std::memory_order_acquire)) {
    }
    windowMaxGapQpc = std::max(windowMaxGapQpc, gapQpc);

    const int64_t currentEstimate = state.estimatedIntervalQpc.load(std::memory_order_acquire);
    const int64_t halfEstimate = currentEstimate > 0 ? currentEstimate / 2 : (qpcFrequency / 500);
    const int64_t baseGapThresholdQpc =
        std::clamp<int64_t>(halfEstimate, std::max<int64_t>(1, qpcFrequency / 2000),
                            std::max<int64_t>(1, qpcFrequency / 500));
    // Raise the burst-head threshold to half the largest gap already observed in this window so
    // >= 2 ms CPU scheduling jitter inside a burst never closes the window mid-burst.
    const int64_t burstGapThresholdQpc = std::max(baseGapThresholdQpc, windowMaxGapQpc / 2);

    // Check per-burst slowdown against the cached faster arrival authority before deciding whether
    // to close the window. Decouple burst-head tracking from windowMaxGapQpc when cachedArrivalQpc
    // is known so a large prior burst-head gap or non-stall hitch cannot mask a drop to steady 1x
    // gaps that sit below windowMaxGapQpc / 2 while still resisting intra-burst jitter below
    // cachedArrivalQpc / 2.
    const int64_t cachedArrivalQpc = state.measuredArrivalIntervalQpc.load(std::memory_order_acquire);
    const int64_t burstTrackThresholdQpc =
        cachedArrivalQpc > 0 ? std::max(baseGapThresholdQpc, cachedArrivalQpc / 2) : burstGapThresholdQpc;
    if (gapQpc >= burstTrackThresholdQpc) {
        const int64_t burstHeadQpc = state.arrivalBurstHeadQpc.load(std::memory_order_acquire);
        const int64_t burstSpanQpc = burstHeadQpc > 0 ? callbackQpc - burstHeadQpc : 0;
        const int64_t dueSpanQpc = cachedArrivalQpc * static_cast<int64_t>(burstCallbacks);
        // Outputs that came well before they were due have not finished their burst: this gap is jitter
        // inside it. Starting a burst here would leave the pause that follows to a single output and
        // read as a slowdown (240 fps 4x, last gap 2.1 ms: 13.6 ms for one output instead of 16.7 for four).
        const bool insideBurst = burstSpanQpc > 0 && burstSpanQpc * 4 < dueSpanQpc * 3;
        if (!insideBurst) {
            state.arrivalBurstHeadQpc.store(callbackQpc, std::memory_order_release);
            state.arrivalBurstCallbacks.store(0, std::memory_order_release);
            if (cachedArrivalQpc > 0 && burstSpanQpc * 2 > dueSpanQpc * 3) {
                // The just-completed burst is already materially slower than the cached faster
                // authority (e.g. 240 -> 60 fps or bursted 4x -> 1x drop): clear the stale
                // authority and rebase the window so prior faster callbacks cannot blend in.
                state.measuredArrivalIntervalQpc.store(0, std::memory_order_release);
                state.arrivalIntervalAuthorityQpc.store(0, std::memory_order_release);
                state.arrivalWindowStartQpc.store(callbackQpc, std::memory_order_release);
                state.arrivalWindowCallbacks.store(0, std::memory_order_release);
                state.arrivalWindowMaxGapQpc.store(0, std::memory_order_release);
                state.arrivalSubThresholdRun.store(0, std::memory_order_release);
                return;
            }
        }
    }

    const int64_t windowStartQpc = state.arrivalWindowStartQpc.load(std::memory_order_acquire);
    if (windowStartQpc <= 0 || callbackQpc <= windowStartQpc) {
        state.arrivalWindowStartQpc.store(callbackQpc, std::memory_order_release);
        state.arrivalWindowCallbacks.store(0, std::memory_order_release);
        state.arrivalWindowMaxGapQpc.store(0, std::memory_order_release);
        state.arrivalSubThresholdRun.store(0, std::memory_order_release);
        return;
    }
    const int64_t spanQpc = callbackQpc - windowStartQpc;
    const int64_t maxWindowSpanQpc = std::max<int64_t>(1, qpcFrequency / 4);  // 250 ms
    if (gapQpc < burstGapThresholdQpc) {
        const uint32_t subThresholdRun = state.arrivalSubThresholdRun.fetch_add(1, std::memory_order_acq_rel) + 1;
        // A valid <= kMaxDLSSFGMultiplier burst has at most (kMaxDLSSFGMultiplier - 1) consecutive
        // intra-burst gaps; reaching kMaxDLSSFGMultiplier consecutive sub-threshold gaps (or
        // staying open past 250 ms) means windowMaxGapQpc is stale from an earlier hitch or wider
        // burst mode, so rebase immediately.
        if (subThresholdRun >= static_cast<uint32_t>(kMaxDLSSFGMultiplier) || spanQpc > maxWindowSpanQpc) {
            state.arrivalWindowStartQpc.store(callbackQpc, std::memory_order_release);
            state.arrivalWindowCallbacks.store(0, std::memory_order_release);
            state.arrivalWindowMaxGapQpc.store(0, std::memory_order_release);
            state.arrivalSubThresholdRun.store(0, std::memory_order_release);
        }
        return;  // intra-burst submission: sample only at burst heads so burst spacing never aliases
    }
    state.arrivalSubThresholdRun.store(0, std::memory_order_release);

    const int64_t minWindowSpanQpc = std::max<int64_t>(1, qpcFrequency / 20);  // 50 ms
    if (callbacks < 4 || spanQpc < minWindowSpanQpc) {
        return;
    }

    const int64_t arrivalIntervalQpc = spanQpc / static_cast<int64_t>(callbacks);
    state.arrivalWindowStartQpc.store(callbackQpc, std::memory_order_release);
    state.arrivalWindowCallbacks.store(0, std::memory_order_release);
    state.arrivalWindowMaxGapQpc.store(0, std::memory_order_release);
    state.arrivalSubThresholdRun.store(0, std::memory_order_release);
    if (arrivalIntervalQpc >= qpcFrequency / 1000 && arrivalIntervalQpc <= qpcFrequency / 10) {
        state.measuredArrivalIntervalQpc.store(arrivalIntervalQpc, std::memory_order_release);
        state.arrivalIntervalAuthorityQpc.store(callbackQpc, std::memory_order_release);
    }
}

// When virtual-lead clamping compresses consecutive burst timestamps below
// minSpacingUs while the stream's own output interval is already at or below
// the publication cap (estimatedIntervalUs >= minSpacingUs), the tight spacing
// is a clock-convergence artifact rather than an above-cap frame rate.
inline bool ShouldBypassCadenceSkipForVirtualLeadClamp(bool clampedVirtualLead, int64_t estimatedIntervalUs,
                                                       int64_t minSpacingUs) {
    return clampedVirtualLead && estimatedIntervalUs > 0 && minSpacingUs > 0 &&
           estimatedIntervalUs >= minSpacingUs;
}

inline int64_t NextFinalOutputTimestampQpc(FinalOutputTimelineState& state, int64_t callbackQpc,
                                           int64_t qpcFrequency, float observedOutputFps,
                                           bool countForSourceGroup = true,
                                           bool* clampedVirtualLeadOut = nullptr) {
    if (clampedVirtualLeadOut)
        *clampedVirtualLeadOut = false;
    if (countForSourceGroup) {
        state.callbacksSinceSourcePresent.fetch_add(1, std::memory_order_relaxed);
        ObserveFinalOutputCallbackArrival(state, callbackQpc, qpcFrequency);
    }

    const int64_t observedInterval = FinalOutputIntervalFromFps(qpcFrequency, observedOutputFps);
    bool sourceGroupExpired = false;
    if (qpcFrequency > 0 && state.sourceGroupIntervalValid.load(std::memory_order_acquire)) {
        const int64_t authorityQpc = state.sourceGroupAuthorityQpc.load(std::memory_order_acquire);
        const int64_t currentEstimate = state.estimatedIntervalQpc.load(std::memory_order_acquire);
        const int64_t authorityTimeout =
            std::max<int64_t>(qpcFrequency / 4, std::max<int64_t>(1, currentEstimate) * 8);
        if (authorityQpc > 0 && callbackQpc > authorityQpc &&
            callbackQpc - authorityQpc > authorityTimeout) {
            bool expected = true;
            if (state.sourceGroupIntervalValid.compare_exchange_strong(
                    expected, false, std::memory_order_acq_rel, std::memory_order_acquire)) {
                state.sourceGroupExpiryCount.fetch_add(1, std::memory_order_relaxed);
                sourceGroupExpired = true;
            }
        }
    }
    // Presentation metrics are only a startup fallback. Streamline can issue
    // its runtime Presents in a CPU burst, so those metrics can temporarily
    // resemble the base rate or an arbitrarily high rate. A complete source
    // group is authoritative only while source boundaries keep arriving. Some
    // Streamline topologies hand every later Present to a worker, so a last
    // transition-era group must expire instead of owning the clock forever.
    if (!state.sourceGroupIntervalValid.load(std::memory_order_acquire)) {
        int64_t sampleInterval = observedInterval;
        uint32_t oldWeight = sourceGroupExpired ? 0u : 7u;
        const int64_t arrivalInterval = state.measuredArrivalIntervalQpc.load(std::memory_order_acquire);
        const int64_t arrivalAuthority = state.arrivalIntervalAuthorityQpc.load(std::memory_order_acquire);
        const int64_t arrivalTtlQpc =
            qpcFrequency > 0 && arrivalInterval > 0
                ? std::clamp<int64_t>(arrivalInterval * 8, std::max<int64_t>(1, qpcFrequency / 10),
                                      std::max<int64_t>(1, qpcFrequency / 2))
                : 0;
        const bool arrivalFresh = qpcFrequency > 0 && arrivalInterval > 0 && arrivalAuthority > 0 &&
                                  callbackQpc >= arrivalAuthority &&
                                  (callbackQpc - arrivalAuthority) <= arrivalTtlQpc;
        if (arrivalFresh && (sampleInterval <= 0 || arrivalInterval < sampleInterval)) {
            sampleInterval = arrivalInterval;
            const int64_t currentEstimate = state.estimatedIntervalQpc.load(std::memory_order_acquire);
            const bool bigDrop = currentEstimate > 0 && arrivalInterval * 4 < currentEstimate * 3;
            oldWeight = (sourceGroupExpired || bigDrop) ? 0u : 1u;
        }
        if (sampleInterval > 0)
            RefineFinalOutputInterval(state, sampleInterval, qpcFrequency, oldWeight);
    }

    int64_t interval = state.estimatedIntervalQpc.load(std::memory_order_acquire);
    if (interval <= 0)
        interval = qpcFrequency > 0 ? std::max<int64_t>(1, qpcFrequency / 120) : 1;

    int64_t previous = state.lastTimestampQpc.load(std::memory_order_acquire);
    for (;;) {
        int64_t next = callbackQpc;
        bool clampedVirtualLead = false;
        int64_t causalAnchorQpc = 0;
        if (previous > 0) {
            next = previous + interval;
            // No image reaches the screen before the runtime Present that
            // delivers it, so the virtual clock never runs behind the callback
            // supplying its pixels. Allowing up to eight intervals of lag let
            // the per-group interval noise random-walk the phase: Talos 3x/4x
            // MFG (logs/20261018_222704) stamped frames up to 27 ms before
            // their callbacks, media received them later than their own
            // timestamps, and the 31 ms A/V content delay no longer covered
            // arrival plus the GPU copy: stretches at -7..-27 ms recorded
            // repeat+skip pairs, a +7..+12 ms stretch was 120/120 unique. A late
            // callback (also a real source stall) therefore starts its phase at
            // the callback; burst spreading only ever leads it.
            if (callbackQpc > next) {
                causalAnchorQpc = callbackQpc - next;
                next = callbackQpc;
            } else if (callbackQpc > 0) {
                // Multi-frame generation can burst up to kMaxDLSSFGMultiplier
                // outputs for one source frame (spanning M - 1 intervals). One
                // extra interval of slack covers boundary jitter, while still
                // bounding a stale clock from running arbitrarily into the
                // future. Keep timestamps monotonic when compressing invalid lead.
                const int64_t maximumVirtualLead =
                    std::max<int64_t>(1, interval * kFinalOutputMaxVirtualLeadIntervals);
                const int64_t latestAllowedTimestamp = callbackQpc + maximumVirtualLead;
                if (next > latestAllowedTimestamp) {
                    next = std::max(previous + 1, latestAllowedTimestamp);
                    clampedVirtualLead = true;
                }
            }
        }
        if (state.lastTimestampQpc.compare_exchange_weak(previous, next, std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
            if (clampedVirtualLead)
                state.virtualLeadClampCount.fetch_add(1, std::memory_order_relaxed);
            if (callbackQpc > 0 && next > callbackQpc) {
                const int64_t virtualLeadQpc = next - callbackQpc;
                int64_t maximum = state.maxVirtualLeadQpc.load(std::memory_order_relaxed);
                while (virtualLeadQpc > maximum &&
                       !state.maxVirtualLeadQpc.compare_exchange_weak(maximum, virtualLeadQpc,
                                                                      std::memory_order_relaxed)) {
                }
            }
            if (causalAnchorQpc > 0) {
                state.causalAnchorCount.fetch_add(1, std::memory_order_relaxed);
                int64_t maximum = state.maxCausalAnchorQpc.load(std::memory_order_relaxed);
                while (causalAnchorQpc > maximum &&
                       !state.maxCausalAnchorQpc.compare_exchange_weak(maximum, causalAnchorQpc,
                                                                       std::memory_order_relaxed)) {
                }
            }
            if (clampedVirtualLeadOut)
                *clampedVirtualLeadOut = clampedVirtualLead;
            return next;
        }
    }
}

// An output the producer could not plan (capture-lock contention) still took a
// slot on the display cadence, but only the next planned output's later callback
// time is known. Advance by one interval without anchoring to that callback, so
// the causality bound applies to the planned output alone instead of pushing it
// one interval further ahead per skipped output.
inline void AdvanceFinalOutputTimelineForSkippedOutput(FinalOutputTimelineState& state, int64_t qpcFrequency,
                                                       float observedOutputFps) {
    NextFinalOutputTimestampQpc(state, 0, qpcFrequency, observedOutputFps, false);
}

inline void ObserveFinalOutputSourcePresent(FinalOutputTimelineState& state, int64_t sourcePresentQpc,
                                            int64_t qpcFrequency) {
    const uint32_t outputsInCompletedGroup =
        state.callbacksSinceSourcePresent.exchange(0, std::memory_order_acq_rel);
    const int64_t previousSourceQpc =
        state.lastSourcePresentQpc.exchange(sourcePresentQpc, std::memory_order_acq_rel);
    if (previousSourceQpc <= 0 || sourcePresentQpc <= previousSourceQpc || outputsInCompletedGroup == 0)
        return;

    const int64_t groupInterval = sourcePresentQpc - previousSourceQpc;
    const int64_t outputInterval = groupInterval / static_cast<int64_t>(outputsInCompletedGroup);
    if (outputInterval <= 0 || qpcFrequency <= 0 || outputInterval < qpcFrequency / 1000 ||
        outputInterval > qpcFrequency / 10) {
        return;
    }
    // A completed source group supplies an exact count/time observation and is
    // stronger than the presentation-FPS fallback used during startup.
    RefineFinalOutputInterval(state, outputInterval, qpcFrequency, 0);
    state.sourceGroupAuthorityQpc.store(sourcePresentQpc, std::memory_order_release);
    state.sourceGroupIntervalValid.store(true, std::memory_order_release);
}

struct DisplayTimingPublicationWatermark {
    uint64_t sequence = 0;
    uint32_t generation = 0;
    bool valid = false;

    explicit operator bool() const {
        return valid;
    }
};

// Snapshot the publication cursor immediately before the runtime Present. The
// corresponding screen-change event must be newer than this watermark, but it
// is deliberately *not* assumed to be the next sequence: the ETW reducer keeps
// a reorder window and can still publish older Presents first.
inline DisplayTimingPublicationWatermark CaptureDisplayTimingPublicationWatermark(
    const SharedDisplayTiming& timing) {
    const uint64_t generationBefore = timing.publicationGeneration.load(std::memory_order_acquire);
    if ((generationBefore & 1u) != 0)
        return {};
    const DisplayTimingStatus status = timing.GetStatus();
    if (status != DisplayTimingStatus::Starting && status != DisplayTimingStatus::Active)
        return {};
    const uint64_t writeSequence = timing.writeSequence.load(std::memory_order_acquire);
    const uint64_t generationAfter = timing.publicationGeneration.load(std::memory_order_acquire);
    if (generationBefore != generationAfter)
        return {};

    DisplayTimingPublicationWatermark result;
    result.sequence = writeSequence;
    result.generation = static_cast<uint32_t>(generationBefore);
    result.valid = true;
    return result;
}

enum class DisplayTimingResolution {
    kPending,
    kResolved,
    kPhaseMismatch,
    kInvalid,
    // The output's nearest sample already belongs to the previous output: this output has no sample of its own
    // (more outputs than screen changes, a dropped event). Never a phase error, and nothing to learn from.
    kClaimed,
};

constexpr uint32_t kFinalOutputDisplayPhaseReacquireMismatches = 4;

inline bool ShouldReacquireFinalOutputDisplayPhase(uint32_t consecutivePhaseMismatches) {
    return consecutivePhaseMismatches >= kFinalOutputDisplayPhaseReacquireMismatches;
}

struct FinalOutputTimestampOrderState {
    int64_t previousQpc = 0;
    int64_t accumulatedShiftQpc = 0;
    int64_t virtualAccumulatedShiftQpc = 0;
};

// Rebase a newly selected capture path exactly once when it enters a timestamp
// domain behind the preceding path (display-correlated final output -> CPU
// base-Present is the common case). The fixed segment offset preserves cadence
// without allowing ordinary encoder backlog to masquerade as a path change.
inline int64_t GetCapturePathContinuityOffsetQpc(int64_t previousAdjustedQpc,
                                                int64_t firstRawQpc) {
    if (previousAdjustedQpc <= 0 || firstRawQpc <= 0 || previousAdjustedQpc < firstRawQpc) {
        return 0;
    }
    return previousAdjustedQpc - firstRawQpc + 1;
}

inline int64_t SaturatingAddFinalOutputQpc(int64_t lhs, int64_t rhs) {
    if (rhs > 0 && lhs > std::numeric_limits<int64_t>::max() - rhs)
        return std::numeric_limits<int64_t>::max();
    if (rhs < 0 && lhs < std::numeric_limits<int64_t>::min() - rhs)
        return std::numeric_limits<int64_t>::min();
    return lhs + rhs;
}

// Pick the immutable base timestamp for the monotonic ordering pass. Resolved
// frames keep their display-normalized timestamp in resolvedTimestampQpc rather
// than reading back the previously shifted presentation timestamp, so repeated
// passes over the same buffered frames remain strictly idempotent.
inline int64_t SelectFinalOutputOrderCandidateQpc(int64_t virtualTimestampQpc,
                                                  int64_t resolvedTimestampQpc,
                                                  bool alreadyResolved) {
    return (alreadyResolved && resolvedTimestampQpc > 0) ? resolvedTimestampQpc
                                                         : virtualTimestampQpc;
}

// A delayed display sample can move the pending source timeline behind a frame
// the encoder already committed. Shift the remaining buffered run as a unit so
// order stays strict without compressing its generated-output intervals. Keep
// resolved and unresolved (virtual-clock) shifts in separate domains so a
// fallback/pending frame dipped behind a positive display residual never
// ratchets subsequent resolved frames further into the future.
inline int64_t PreserveFinalOutputTimestampOrder(FinalOutputTimestampOrderState& state,
                                                 int64_t candidateQpc,
                                                 bool resolvedDomain = true) {
    int64_t& domainShiftQpc =
        resolvedDomain ? state.accumulatedShiftQpc : state.virtualAccumulatedShiftQpc;
    int64_t shiftedQpc = SaturatingAddFinalOutputQpc(candidateQpc, domainShiftQpc);
    if (state.previousQpc > 0 && shiftedQpc <= state.previousQpc) {
        if (state.previousQpc == std::numeric_limits<int64_t>::max()) {
            shiftedQpc = std::numeric_limits<int64_t>::max();
        } else {
            const int64_t targetQpc = state.previousQpc + 1;
            const int64_t adjustmentQpc =
                (shiftedQpc < 0 && targetQpc > std::numeric_limits<int64_t>::max() + shiftedQpc)
                    ? std::numeric_limits<int64_t>::max()
                    : targetQpc - shiftedQpc;
            domainShiftQpc = SaturatingAddFinalOutputQpc(domainShiftQpc, adjustmentQpc);
            shiftedQpc = targetQpc;
        }
    }
    state.previousQpc = shiftedQpc;
    return shiftedQpc;
}

// Display ETW supplies two distinct signals: the cadence of actual screen
// changes and a common virtual-to-display correlation phase. That phase can
// contain Present-to-screen transport latency and slow drift between the two
// clocks; neither belongs on the recording source timeline. Adding it to every
// source timestamp makes otherwise available pixels look arbitrarily far in
// the future and can exhaust the shared texture pool. Remove the learned
// common phase while retaining the per-sample cadence residual around the
// virtual final-output clock.
//
// The residual is only a cadence while the sample is a screen time. A deferred
// completion the vertical-blank clock could not answer for carries the moment
// the driver latched the flip, and that lead over the scanout varies by
// milliseconds between the two frames of a generated pair - measured in Talos
// under FSR frame generation at four times the standard deviation the same
// frames had at Present, with published intervals shorter than the panel's own
// minimum. Writing that onto a recording's source timestamps would put jitter
// into the file the game never had, so the caller keeps the virtual cadence for
// those samples; see ResolveDisplayTimingAfterWatermark's screenTimeResolved.
inline int64_t NormalizeFinalOutputDisplayTimestampQpc(int64_t virtualTimestampQpc,
                                                       int64_t displayTimestampQpc,
                                                       int64_t smoothedCorrelationPhaseQpc) {
    if (virtualTimestampQpc <= 0 || displayTimestampQpc <= 0)
        return virtualTimestampQpc;

    const int64_t measuredPhaseQpc = displayTimestampQpc - virtualTimestampQpc;
    const int64_t cadenceCorrectionQpc = measuredPhaseQpc - smoothedCorrelationPhaseQpc;
    if (cadenceCorrectionQpc > 0 &&
        virtualTimestampQpc > std::numeric_limits<int64_t>::max() - cadenceCorrectionQpc) {
        return std::numeric_limits<int64_t>::max();
    }
    if (cadenceCorrectionQpc < 0 &&
        virtualTimestampQpc < std::numeric_limits<int64_t>::min() - cadenceCorrectionQpc) {
        return std::numeric_limits<int64_t>::min();
    }
    return virtualTimestampQpc + cadenceCorrectionQpc;
}

// Resolve one virtual final-output timestamp against ordered display samples
// published after its pre-Present watermark. Waiting until a sample at or
// beyond the target exists makes the nearest choice stable. minimumSequence
// prevents a later captured output from reusing an earlier output's sample.
// `screenTimeResolved`, when supplied, reports whether the matched sample is a
// screen time or the flip-latch timestamp a deferred completion carries while
// the display's vertical-blank clock cannot answer for it. The caller needs it
// because the cadence residual below is only a cadence when the sample is one.
inline DisplayTimingResolution ResolveDisplayTimingAfterWatermark(
    const SharedDisplayTiming& timing, uint64_t publicationWatermark, uint32_t generation,
    uint64_t minimumSequence, int64_t targetTimestampQpc, int64_t qpcFrequency,
    int64_t maximumDistanceQpc, uint64_t* matchedSequence, int64_t* timestampQpc,
    bool* screenTimeResolved = nullptr) {
    if (screenTimeResolved)
        *screenTimeResolved = true;
    if (targetTimestampQpc <= 0 || qpcFrequency <= 0 || maximumDistanceQpc <= 0 ||
        !matchedSequence || !timestampQpc)
        return DisplayTimingResolution::kInvalid;
    if (publicationWatermark == UINT64_MAX)
        return DisplayTimingResolution::kInvalid;

    const uint64_t generationBefore = timing.publicationGeneration.load(std::memory_order_acquire);
    if ((generationBefore & 1u) != 0 || static_cast<uint32_t>(generationBefore) != generation)
        return DisplayTimingResolution::kInvalid;

    const uint64_t writeSequence = timing.writeSequence.load(std::memory_order_acquire);
    const uint64_t firstAllowedSequence =
        std::max(publicationWatermark + 1, std::max<uint64_t>(1, minimumSequence));
    if (firstAllowedSequence > writeSequence) {
        const DisplayTimingStatus status = timing.GetStatus();
        return status == DisplayTimingStatus::Starting || status == DisplayTimingStatus::Active
                   ? DisplayTimingResolution::kPending
                   : DisplayTimingResolution::kInvalid;
    }

    const uint64_t earliestAvailable =
        writeSequence >= DISPLAY_TIMING_RING_SIZE ? writeSequence - DISPLAY_TIMING_RING_SIZE + 1 : 1;
    if (firstAllowedSequence < earliestAvailable)
        return DisplayTimingResolution::kInvalid;

    uint64_t previousSequence = 0;
    int64_t previousTimestampQpc = 0;
    bool previousScreenTime = true;
    uint64_t selectedSequence = 0;
    int64_t selectedTimestampQpc = 0;
    bool selectedScreenTime = true;
    for (uint64_t sequence = firstAllowedSequence;; ++sequence) {
        int64_t screenTimeUs = 0;
        int64_t presentStartTimeUs = 0;
        bool candidateScreenTime = false;
        if (!timing.Read(sequence, screenTimeUs, presentStartTimeUs, candidateScreenTime))
            return DisplayTimingResolution::kInvalid;
        const int64_t candidateTimestampQpc = DisplayTimingUsToQpc(screenTimeUs, qpcFrequency);
        if (candidateTimestampQpc <= 0)
            return DisplayTimingResolution::kInvalid;
        if (candidateTimestampQpc < targetTimestampQpc) {
            previousSequence = sequence;
            previousTimestampQpc = candidateTimestampQpc;
            previousScreenTime = candidateScreenTime;
        } else {
            selectedSequence = sequence;
            selectedTimestampQpc = candidateTimestampQpc;
            selectedScreenTime = candidateScreenTime;
            if (previousSequence != 0 &&
                targetTimestampQpc - previousTimestampQpc <= candidateTimestampQpc - targetTimestampQpc) {
                selectedSequence = previousSequence;
                selectedTimestampQpc = previousTimestampQpc;
                selectedScreenTime = previousScreenTime;
            }
            break;
        }

        if (sequence == writeSequence)
            break;
    }

    const uint64_t generationAfter = timing.publicationGeneration.load(std::memory_order_acquire);
    if (generationBefore != generationAfter)
        return DisplayTimingResolution::kInvalid;
    if (selectedSequence == 0) {
        const DisplayTimingStatus status = timing.GetStatus();
        return status == DisplayTimingStatus::Starting || status == DisplayTimingStatus::Active
                   ? DisplayTimingResolution::kPending
                   : DisplayTimingResolution::kInvalid;
    }

    // Once the consumer has calibrated the CPU-Present to display phase, a
    // regular generated-output stream makes the nearest sample much closer
    // than one display interval. Startup deliberately supplies a wider bound:
    // NVIDIA can hold several already-Presented images in its hardware pacer,
    // so rejecting the first offset at 20 ms would prevent phase calibration
    // forever. The caller owns that confidence-dependent bound.
    const int64_t distanceQpc = selectedTimestampQpc >= targetTimestampQpc
                                    ? selectedTimestampQpc - targetTimestampQpc
                                    : targetTimestampQpc - selectedTimestampQpc;

    // minimumSequence keeps a later output off an earlier output's sample, but it must not hand this output the
    // next one instead: when the claimed sample is the nearer one, the next sample belongs to the next output.
    // Taking it shifted every later match by one sample and taught the phase that shift, which the next match
    // compounded: Talos post-FSR DLSS-G walked from 16 ms to 528 ms across three menu transitions, and phase
    // reacquire relocked on the already-advanced sequence (20261019_195220).
    if (minimumSequence > publicationWatermark + 1 && minimumSequence - 1 >= earliestAvailable) {
        int64_t claimedScreenTimeUs = 0;
        int64_t claimedPresentStartUs = 0;
        bool claimedScreenTime = false;
        if (timing.Read(minimumSequence - 1, claimedScreenTimeUs, claimedPresentStartUs, claimedScreenTime)) {
            const int64_t claimedTimestampQpc = DisplayTimingUsToQpc(claimedScreenTimeUs, qpcFrequency);
            const int64_t claimedDistanceQpc = claimedTimestampQpc >= targetTimestampQpc
                                                   ? claimedTimestampQpc - targetTimestampQpc
                                                   : targetTimestampQpc - claimedTimestampQpc;
            if (claimedTimestampQpc > 0 && claimedDistanceQpc < distanceQpc)
                return DisplayTimingResolution::kClaimed;
        }
    }

    if (distanceQpc > maximumDistanceQpc)
        return DisplayTimingResolution::kPhaseMismatch;

    *matchedSequence = selectedSequence;
    *timestampQpc = selectedTimestampQpc;
    if (screenTimeResolved)
        *screenTimeResolved = selectedScreenTime;
    return DisplayTimingResolution::kResolved;
}

}  // namespace ce::capture_policy
