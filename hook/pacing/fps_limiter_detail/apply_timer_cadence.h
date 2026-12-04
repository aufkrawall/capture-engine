#pragma once

// Out-of-line FpsLimiter member definitions for the timer phase of Apply(): the
// one duplicate window a site that is already pacing may still skip, the local
// cadence wait, the release it settles, the placement its wait arms and the
// lines that report it. Included by fps_limiter.h after the class body; kept
// inline so the hot path is unchanged. The phases are ordered in
// fps_limiter_detail/apply.h and the values they hand over are
// fps_limiter_detail/apply_phases.h.

#include "common/logging/log_meter.h"
#include "hook/pacing/fps_limiter.h"

// kFinished is the return the inline code made inside the duplicate window;
// kContinue means the coordinator simply returns after this phase.
inline ce::fps_limiter_detail::ApplyPhaseOutcome FpsLimiter::RunApplyTimerCadence(
    const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
    uint32_t effectiveMode, bool explicitReflexMode, bool strictGrid, bool useDuplicateWindow,
    class ReleaseForecastScope& releaseForecastScope) {
    // The values the timer phase below still reads, under the names it reads
    // them; fps_limiter_detail/apply_phases.h carries the data.
    LARGE_INTEGER nowQpc;
    nowQpc.QuadPart = frame.nowQpc;
    const bool interposerOutput = frame.interposerOutput;
    const bool fgActive = frame.fgActive;
    const int fgMultiplier = frame.fgMultiplier;
    const int targetFps = frame.targetFps;
    const bool usingCaptureSync = frame.usingCaptureSync;
    const uint32_t configuredMode = frame.configuredMode;
    int effectiveTargetFps = plan.effectiveTargetFps;
    const int cadenceScale = plan.cadenceScale;
    const int cadenceTargetFps = plan.cadenceTargetFps;
    int presentTargetFps = plan.presentTargetFps;

    // =====================================================================
    // Timer-based limiting (basic, and the native modes' fallback). The
    // final-output FG adjustment above is common to every mode.
    // =====================================================================

    isActivelyLimiting_.store(true, std::memory_order_relaxed);

    if (effectiveTargetFps <= 0)
        effectiveTargetFps = 60;
    if (presentTargetFps <= 0)
        presentTargetFps = effectiveTargetFps;

    const bool localCadenceFirstFrame = localTargetTime_ == 0;
    // The one remaining skip: a callback the call site can prove is a second
    // entry for the frame the previous one already paced. It spends no cadence
    // slot and never advances the cadence stats, so a site that cannot prove
    // that lets the frame it carried through unpaced while its own instFps still
    // reads the target - HotS + DXVK presented 142.84 fps against a 140 cap with
    // instFps=140.0, one skipped slot per 35 paced frames. Only a
    // duplicate-capable site may reach this block at all (see
    // ShouldUseDuplicatePresentWindow).
    if (!usingCaptureSync && !localCadenceFirstFrame && lastApplyReturnQpc != 0 && useDuplicateWindow) {
        LARGE_INTEGER activeDedupQpc;
        activeDedupQpc.QuadPart = ReadClock();
        int64_t activeDedupTicks = qpcFrequency / 500;  // 2ms maximum duplicate window.
        int64_t intervalTicks = qpcFrequency / presentTargetFps;
        if (intervalTicks < 1) {
            intervalTicks = 1;
        }
        const int64_t intervalBoundTicks = intervalTicks / 3;
        if (intervalBoundTicks > 0 && intervalBoundTicks < activeDedupTicks) {
            activeDedupTicks = intervalBoundTicks;
        }
        const int64_t minDedupTicks = qpcFrequency / 2000;  // 0.5ms minimum for timer jitter.
        if (activeDedupTicks < minDedupTicks) {
            activeDedupTicks = minDedupTicks;
        }

        const int64_t sinceReturnTicks = activeDedupQpc.QuadPart - lastApplyReturnQpc;
        if (sinceReturnTicks >= 0 && sinceReturnTicks < activeDedupTicks) {
            applyActiveDedupCount_++;
            lastActualWaitUs_ = 0;
            const int64_t sinceReturnUs = (sinceReturnTicks * 1000000) / qpcFrequency;
            const int64_t activeDedupUs = (activeDedupTicks * 1000000) / qpcFrequency;
            // Rate-limited to the first few and then a heartbeat: a line per skip
            // would cost more than the 2ms window it reports. The site is the
            // signal - a skip at a site whose callbacks are unique per frame is
            // an unpaced frame, an invariant violation and never a duplicate.
            if (ce::log_meter::ShouldLogCadence(applyActiveDedupCount_, 8, 1024)) {
                TraceLog(
                    "Apply: ACTIVE dedup sync=%s mode=%u configured=%u target=%d effective=%d "
                    "sinceReturnUs=%lld thresholdUs=%lld activeDedup=%u inactiveDedup=%u site=%u",
                    usingCaptureSync ? "capture" : "general", effectiveMode, configuredMode, targetFps,
                    effectiveTargetFps, sinceReturnUs, activeDedupUs, applyActiveDedupCount_, applyDedupCount_,
                    static_cast<unsigned>(frame.site));
                HookLog(
                    "FPS Limiter: duplicate window passed a callback unpaced (site=%u, sync=%s, target=%d, "
                    "effective=%d, sinceReturnUs=%lld, windowUs=%lld, activeDedup=%u, inactiveDedup=%u)",
                    static_cast<unsigned>(frame.site), usingCaptureSync ? "capture" : "general", targetFps,
                    effectiveTargetFps, sinceReturnUs, activeDedupUs, applyActiveDedupCount_, applyDedupCount_);
            }
            return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
        }
    }

    NoteFrameWorkForFrontLoadedRelease(nowQpc.QuadPart, cadenceTargetFps, cadenceScale, localCadenceFirstFrame);

    // Timer fallback/basic/FG fallback pacing is hook-local.  Waiting for
    // the helper process here is fragile because per-game config can enable
    // the limiter after startup; an unanswered event used to cost one full
    // timeout per frame before local fallback ran.
    const auto cadence = RunLocalCadence(cadenceTargetFps, cadenceScale, usingCaptureSync);
    if (interposerOutput) {
        NoteInterposerGroupCadence(cadence, fgMultiplier);
    }
    releaseForecastScope.SettleAndPublish(
        cadence.releaseQpc, localTargetTime_, CadenceIntervalTicks(cadenceTargetFps, cadenceScale),
        (frame.site == ce::fps_limiter_policy::PresentSite::kUniqueApplicationPresent || interposerOutput) &&
            !fgActive && cadenceScale == 1);

    // A missed deadline on a frame the release owned is the only evidence the
    // budget was too small; feed it back before sizing the next one.
    NoteFrontLoadedLateness(cadence.lateUs);
    // And the screen times say whether the frame's GPU half is still finishing
    // after the deadline, which is the other half of the same question.
    UpdateFrontLoadGpuHeadroom();

    // Front-loaded placement: the deadline and the pre-present wait above are
    // unchanged, so the cap and the grid phase never depend on the release
    // running at all - it only decides how late the game starts the frame it
    // presents. See fps_limiter_detail/front_load.h.
    ArmFrontLoadedRelease(ce::fps_limiter_policy::ShouldFrontLoadCadenceWait(
                              strictGrid, frame.allowPostPresentReflexCadence, fgActive,
                              reflexPostPresentCadencePending_, usingCaptureSync),
                          effectiveTargetFps);
    ArmGeneratedOutputGatedRelease(frame.site,
                                   ce::runtime_input_site_policy::ShouldGateReleaseOnGeneratedOutputs(
                                       frame.site, fgActive, fgMultiplier, frame.allowPostPresentReflexCadence,
                                       reflexPostPresentCadencePending_),
                                   fgActive, fgMultiplier, effectiveTargetFps);
    if (localCadenceFirstFrame) {
        TraceLog(
            "Apply: LOCAL timer start sync=%s mode=%u configured=%u target=%d effective=%d group=%d/%d "
            "firstWaitUs=%lld firstLateUs=%lld site=%u strictGrid=%d dedupWindow=%d",
            usingCaptureSync ? "capture" : "general", effectiveMode, configuredMode, targetFps, effectiveTargetFps,
            cadenceTargetFps, cadenceScale, cadence.scheduledWaitUs,
            cadence.lateUs, static_cast<unsigned>(frame.site), strictGrid ? 1 : 0, useDuplicateWindow ? 1 : 0);
        HookLog(
            "FPS Limiter: Local timer cadence active (sync=%s, mode=%u, target=%d, effective=%d, site=%u, "
            "strictGrid=%d, dedupWindow=%d)",
            usingCaptureSync ? "capture" : "general", effectiveMode, targetFps, effectiveTargetFps,
            static_cast<unsigned>(frame.site), strictGrid ? 1 : 0, useDuplicateWindow ? 1 : 0);
    }
    EmitLocalCadenceStats(cadence, presentTargetFps);

    // Record time Apply() returned so sequential duplicate presents
    // (e.g. DXVK Present+PresentEx) are deduped on the next call.
    nowQpc.QuadPart = ReadClock();
    lastApplyReturnQpc = nowQpc.QuadPart;
    return ce::fps_limiter_detail::ApplyPhaseOutcome::kContinue;
}
