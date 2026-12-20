#include "media_main_internal.h"
#include "media_main_encoder_session.h"

void MediaEncoderSession::RefreshInjectFinalOutputDisplayTiming(size_t firstNewBufferedFrame) {
    if (!MediaState().pSharedMem || qpcFreq.QuadPart <= 0)
        return;

    const auto refreshResult = injectDisplayTimingEngine.Refresh(
        MediaState().pSharedMem->displayTiming, bufferedInjectFrames, firstNewBufferedFrame,
        lastEmittedInjectSourceQpc, qpcFreq.QuadPart,
        [&](const ce::capture_policy::FinalOutputPathTransitionEvent& ev) {
            if (ev.transitionCount <= 8 || (ev.transitionCount % 120ull) == 0) {
                LogInfo(
                    "[Inject Timestamp Path] transition=%s->%s frame=%u rawTimestamp=%lld "
                    "continuityOffsetUs=%lld count=%llu",
                    ev.previousFinalOutput ? "final-output" : "base-present",
                    ev.finalOutput ? "final-output" : "base-present", ev.frameIndex,
                    static_cast<long long>(ev.rawTimestampQpc),
                    static_cast<long long>(qpcToUs(ev.continuityOffsetQpc)),
                    static_cast<unsigned long long>(ev.transitionCount));
            }
        },
        [&](const ce::capture_policy::FinalOutputPhaseReacquireEvent& ev) {
            LogInfo(
                "[Inject DLSS FG] display transport phase reacquire: retiredPhaseUs=%lld "
                "count=%llu (virtual CFR cadence remained authoritative)",
                static_cast<long long>(qpcToUs(ev.retiredPhaseQpc)),
                static_cast<unsigned long long>(ev.reacquireCount));
        });

    const DWORD now = GetTickCount();
    if (refreshResult.sawFinalOutput && now - injectDisplayTimingLastLog >= 1000) {
        const auto& metrics = injectDisplayTimingEngine.Metrics();
        LogInfo(
            "[Inject DLSS FG] final-output timing: resolved=%llu latchOnly=%llu fallback=%llu pendingNow=%llu "
            "pendingPassSum=%llu correlationPhaseUs=%lld timestampCorrectionUs=%lld orderShiftUs=%lld/%lld "
            "displayStatus=%u writeSequence=%llu retentionCap=%zu phaseReservePeak=%zu path=%s transitions=%llu "
            "phaseReacquire=%llu mismatchStreak=%u claimed=%llu",
            static_cast<unsigned long long>(metrics.resolvedCount),
            static_cast<unsigned long long>(metrics.latchOnlyCount),
            static_cast<unsigned long long>(metrics.fallbackCount),
            static_cast<unsigned long long>(refreshResult.pendingThisPass),
            static_cast<unsigned long long>(metrics.pendingPassSum),
            static_cast<long long>(metrics.offsetValid ? qpcToUs(metrics.offsetQpc) : 0),
            static_cast<long long>(qpcToUs(injectTimestampPhaseCurrentQpc)),
            static_cast<long long>(qpcToUs(refreshResult.maxResolvedOrderShiftQpc)),
            static_cast<long long>(qpcToUs(refreshResult.maxVirtualOrderShiftQpc)),
            static_cast<unsigned>(MediaState().pSharedMem->displayTiming.GetStatus()),
            static_cast<unsigned long long>(
                MediaState().pSharedMem->displayTiming.writeSequence.load(std::memory_order_acquire)),
            injectTimestampRetentionLimit, injectTimestampPhaseReservePeak,
            metrics.finalOutputPathActive ? "final-output" : "base-present",
            static_cast<unsigned long long>(metrics.pathTransitionCount),
            static_cast<unsigned long long>(metrics.phaseReacquireCount),
            metrics.phaseMismatchStreak, static_cast<unsigned long long>(metrics.claimedCount));
        injectDisplayTimingLastLog = now;
    }
}
