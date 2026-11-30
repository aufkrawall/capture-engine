#pragma once

// The limiter's 120-frame cadence report. Split out of apply.h so the hot
// Apply() path stays readable and the unit stays under the source-size
// ceiling; the emission itself is rate-limited by the stats window.

#include "hook/pacing/fps_limiter.h"

#include <cstdio>

inline void FpsLimiter::EmitLocalCadenceStats(const LocalCadenceResult& cadence, int effectiveTargetFps) {
    if (!cadence.emitStats) {
        return;
    }

    const PresentToDisplaySnapshot p2dDiagnostics = SnapshotPresentToDisplay();
    // How precisely the waits returned and whether the frame reached the GPU before them: the two
    // parts of the present timeline's jitter that are CE's own (see NoteSmartWaitWake, PreWaitSubmission).
    const SmartWaitWindow& wake = cadence.statsSmartWait;
    char wakeText[256];
    snprintf(wakeText, sizeof(wakeText),
             "wake(n=%u lateMeanUs=%lld lateMaxUs=%lld late=%u timerLate=%u marginUs=%lld fineMeanUs=%lld) "
             "preWaitSubmits=%u submitMaxUs=%lld",
             wake.waits, wake.waits != 0 ? wake.lateUsSum / static_cast<int64_t>(wake.waits) : 0, wake.lateUsMax,
             wake.fineLate + wake.timerLate, wake.timerLate, adaptiveFineMarginUs_,
             wake.waits != 0 ? wake.fineUsSum / static_cast<int64_t>(wake.waits) : 0, cadence.statsPreWaitSubmits,
             cadence.statsPreWaitSubmitUsMax);
    // Which timestamps the pre-limiter captures of this window got (fps_limiter_detail/release_forecast.h).
    char stampText[192];
    fps_limiter_detail::FormatReleaseForecastWindow(releaseForecast_.TakeWindow(), qpcFrequency, stampText,
                                                    sizeof(stampText));
    // Paced vs escaped over the SAME window. avgFps/instFps are paced-apply rates, so a window that let
    // callbacks through the duplicate-present window reads "on target" while more frames than that reach
    // the swapchain. Counting the escapes needs a delta, never the raw counter: applyActiveDedupCount_ is
    // process-cumulative and survives every cadence restart that zeroes cadence.frameCount, so ten minutes
    // at 140 fps would report ~2400 escapes against 120 paced frames after a cap change, and never heal.
    // The paced side is exact by construction - the emit gate in frame_pacing.h fires on every 120th paced
    // apply - but this emission is not the only consumer of that gate: the two Reflex cadence emitters take
    // an emitStats window without latching here, so one delta can cover more than one timer window. That
    // makes the implied rate an upper bound, never a way to hide an escape. A restart inside a window folds
    // that window's tail escapes forward, which is why a cadence's first window prints counts and no rate.
    //
    // The key names the mechanism, not a verdict on the output: a lock-contention pass
    // (concurrentApplySkips_) also presents unpaced without advancing the grid and is reported by the
    // boundary-admission line below. At a scaled grid one paced callback covers `scale` presented outputs
    // and which output an escape carried is not observable here, so the implied rate is base-cadence only.
    // HotS under DXVK 2026-11-30: configured 140, line read instFps=140.0/avgFps~139, presented 142.8 fps
    // (median present interval 7001us) with 17 of every 600 slots escaped - the invariant, the arithmetic
    // and the presentation-meter cross-check are in llm-wiki/frame-pacing-and-limiter.md.
    constexpr uint32_t kPacedPerWindow = 120;
    const uint32_t dedupSkipped = applyActiveDedupCount_ - statsSnapshotActiveDedup_;
    statsSnapshotActiveDedup_ = applyActiveDedupCount_;
    char pacingText[128];
    if (dedupSkipped == 0) {
        snprintf(pacingText, sizeof(pacingText), "pacing=paced:%u dedupSkipped:0", kPacedPerWindow);
    } else if (localIntervalScale_ > 1) {
        // One paced callback covers `scale` presented outputs and which output an escape carried is not
        // observable here, so the counts stand without a rate.
        snprintf(pacingText, sizeof(pacingText), "pacing=paced:%u dedupSkipped:%u scale=%d [DEDUP ESCAPE]",
                 kPacedPerWindow, dedupSkipped, localIntervalScale_);
    } else if (cadence.frameCount == kPacedPerWindow) {
        // This cadence's first window: a restart zeroes the paced count but not the escape counter, so the
        // delta can still hold the previous cadence's tail and a rate from it would be off by that much.
        snprintf(pacingText, sizeof(pacingText), "pacing=paced:%u dedupSkipped:%u epoch=first [DEDUP ESCAPE]",
                 kPacedPerWindow, dedupSkipped);
    } else {
        // Every escaped callback that reaches the screen adds a present that the grid never paid for, so
        // the rate bound is target * (paced + escaped) / paced - an upper bound, because an unpaced
        // present still costs the game its own frame time.
        const uint32_t slots = kPacedPerWindow + dedupSkipped;
        const int64_t impliedMaxFps =
            (static_cast<int64_t>(effectiveTargetFps) * slots + kPacedPerWindow / 2) / kPacedPerWindow;
        snprintf(pacingText, sizeof(pacingText), "pacing=paced:%u dedupSkipped:%u impliedMaxFps=%lld [DEDUP ESCAPE]",
                 kPacedPerWindow, dedupSkipped, impliedMaxFps);
    }

    // The full line goes to fps_limiter_trace.log; hook_debug.log gets the short form only once the
    // trace file stops taking lines (cap reached or debug logging off), so the stats are never logged twice.
    // The pacing verdict sits ahead of the two variable-width blobs because TraceLog formats into
    // sizeof(buf) - 32 bytes and drops the tail silently: whatever follows a long wake/stamp text is
    // what disappears.
    const bool traced = TraceLog(
        "Apply: LOCAL timer stats frames=%u scheduledWaitUs=%lld actualWaitUs=%lld lateUs=%lld "
        "avgFps=%.1f instFps=%.1f target=%d waited=%u late=%u avgLateUs=%lld maxLateUs=%lld "
        "resets=%u phaseSkipped=%u dedup=%u activeDedup=%u frontLoad=%d budgetUs=%lld "
        "workCeilingUs=%lld headroomUs=%lld gpuHeadroomUs=%lld p2dUs=%lld p2dFloorUs=%lld overruns=%u "
        "releaseWaitUs=%lld releases=%u %s %s%s",
        cadence.frameCount, cadence.scheduledWaitUs, cadence.actualWaitUs, cadence.lateUs, cadence.avgFps,
        cadence.instantFps, effectiveTargetFps, cadence.statsWaitedFrames, cadence.statsLateFrames,
        cadence.statsAvgLateUs, cadence.statsMaxLateUs, cadence.statsResetFrames,
        cadence.statsSkippedGridSlots, applyDedupCount_, applyActiveDedupCount_,
        timerPostPresentPending_ ? 1 : 0, frameWorkBudgetUs_, observedFrameWorkCeilingUs_,
        frontLoadHeadroomUs_, frontLoadGpuHeadroomUs_, p2dDiagnostics.recentUs, p2dDiagnostics.floorUs,
        frontLoadOverrunCount_, lastFrontLoadedReleaseWaitUs_, frontLoadedReleaseCount_, pacingText, wakeText,
        stampText);
    if (!traced) {
        HookLog(
            "FPS Limiter: Local timer stats (%u frames): lastWait=%lldus late=%lldus avgFps=%.1f "
            "instFps=%.1f target=%d waited=%u lateFrames=%u resets=%u phaseSkipped=%u activeDedup=%u "
            "frontLoad=%d p2dUs=%lld p2dFloorUs=%lld %s %s%s",
            cadence.frameCount, cadence.actualWaitUs, cadence.lateUs, cadence.avgFps, cadence.instantFps,
            effectiveTargetFps, cadence.statsWaitedFrames, cadence.statsLateFrames, cadence.statsResetFrames,
            cadence.statsSkippedGridSlots, applyActiveDedupCount_, timerPostPresentPending_ ? 1 : 0,
            p2dDiagnostics.recentUs, p2dDiagnostics.floorUs, pacingText, wakeText, stampText);
    }
    if (cadence.statsBoundaryCallbacks > 0 || cadence.statsGeneratedPasses > 0 ||
        cadence.statsConcurrentSkips > 0 || cadence.statsGroupResets > 0) {
        // Rate-limited by the 120-frame stats window. A nonzero concurrent
        // skip while a real-boundary limiter is active is an invariant
        // violation: boundary owners block on the cadence lock and
        // generated slots never touch it, so this must not increase.
        HookLog(
            "FPS Limiter: boundary admission stats: boundaryCallbacks=%u pacedGroups=%u generatedPasses=%u "
            "groupResets=%u concurrentSkips=%u%s",
            cadence.statsBoundaryCallbacks, cadence.statsPacedGroups, cadence.statsGeneratedPasses,
            cadence.statsGroupResets, cadence.statsConcurrentSkips,
            cadence.statsConcurrentSkips > 0 ? " [INVARIANT VIOLATION: unpaced lock-contention escape]" : "");
    }
}
