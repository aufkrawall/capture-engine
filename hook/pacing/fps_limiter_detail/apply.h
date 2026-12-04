#pragma once

// Out-of-line FpsLimiter member definitions. Included by fps_limiter.h
// after the class body; kept inline so the hot path is unchanged.

#include "common/logging/log_meter.h"
#include "hook/pacing/fps_limiter.h"

inline void FpsLimiter::Apply(bool allowPostPresentReflexCadence, ce::fps_limiter_policy::PresentSite site) {
    // Settles the pre-limiter capture's stamp claim on every path; see fps_limiter_detail/release_forecast.h.
    ReleaseForecastScope releaseForecastScope(*this);
    if (PassBecauseRuntimeInputOwnsPacing(site, allowPostPresentReflexCadence)) {
        return;
    }
    if (allowPostPresentReflexCadence) {
        postPresentOwnerThreadId_.store(GetCurrentThreadId(), std::memory_order_release);
    }

    // The per-call configuration snapshot and the inactive path; see
    // fps_limiter_detail/apply_prepare.h.
    ce::fps_limiter_detail::ApplyFrame frame;
    if (!PrepareApplyFrame(site, allowPostPresentReflexCadence, frame)) {
        return;
    }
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
    if (ApplyInactivePhase(frame) == ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }
    loggedInactive_ = false;  // Reset so transitions back to inactive are logged

    // The cadence plan this call paces on and the output group it classifies
    // into; see fps_limiter_detail/apply_admission.h.
    const auto plan = ResolveApplyPacingPlan(frame);
    int effectiveTargetFps = plan.effectiveTargetFps;
    const int cadenceScale = plan.cadenceScale;
    const int cadenceTargetFps = plan.cadenceTargetFps;
    int presentTargetFps = plan.presentTargetFps;
    uint32_t interposerOutputIndex = 0;
    if (AdmitApplyOutputGroup(frame, plan, interposerOutputIndex) ==
        ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }
    if (interposerOutputIndex > 0) {
        SpaceInterposerOutput(interposerOutputIndex);
        return;
    }

    bool strictGrid = false;
    bool useDuplicateWindow = false;
    // Held for the rest of Apply(): the cadence this call waits on stays owned
    // until it returns. See AcquireApplyCadenceGate().
    std::unique_lock<std::mutex> cadenceLock(cadenceMutex_, std::defer_lock);
    if (!AcquireApplyCadenceGate(frame, cadenceLock, strictGrid, useDuplicateWindow)) {
        return;
    }
    if (ApplyDuplicatePresentSkip(frame, useDuplicateWindow) ==
        ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }
    RecheckNativePacingApis();

    // The limiter mode this call resolves to, its transition line and the
    // API-native hand-off; see fps_limiter_detail/apply_mode.h.
    const ce::fps_limiter_detail::ApplyModePlan mode = ResolveApplyLimiterMode(frame);
    NoteApplyModeTransition(frame, plan, mode);
    if (TryHandOffToExternalNativePacing(frame, plan, mode) ==
        ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }

    // The Reflex phase and its own fallbacks; see fps_limiter_detail/apply_reflex.h.
    if (RunApplyReflexPhase(frame, plan, mode) == ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }

    // The resolved mode the timer path logs, under the name it logs it.
    const uint32_t effectiveMode = mode.effectiveMode;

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
                    static_cast<unsigned>(site));
                HookLog(
                    "FPS Limiter: duplicate window passed a callback unpaced (site=%u, sync=%s, target=%d, "
                    "effective=%d, sinceReturnUs=%lld, windowUs=%lld, activeDedup=%u, inactiveDedup=%u)",
                    static_cast<unsigned>(site), usingCaptureSync ? "capture" : "general", targetFps,
                    effectiveTargetFps, sinceReturnUs, activeDedupUs, applyActiveDedupCount_, applyDedupCount_);
            }
            return;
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
        (site == ce::fps_limiter_policy::PresentSite::kUniqueApplicationPresent || interposerOutput) && !fgActive &&
            cadenceScale == 1);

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
                              strictGrid, allowPostPresentReflexCadence, fgActive,
                              reflexPostPresentCadencePending_, usingCaptureSync),
                          effectiveTargetFps);
    ArmGeneratedOutputGatedRelease(site,
                                   ce::runtime_input_site_policy::ShouldGateReleaseOnGeneratedOutputs(
                                       site, fgActive, fgMultiplier, allowPostPresentReflexCadence,
                                       reflexPostPresentCadencePending_),
                                   fgActive, fgMultiplier, effectiveTargetFps);
    if (localCadenceFirstFrame) {
        TraceLog(
            "Apply: LOCAL timer start sync=%s mode=%u configured=%u target=%d effective=%d group=%d/%d "
            "firstWaitUs=%lld firstLateUs=%lld site=%u strictGrid=%d dedupWindow=%d",
            usingCaptureSync ? "capture" : "general", effectiveMode, configuredMode, targetFps, effectiveTargetFps,
            cadenceTargetFps, cadenceScale, cadence.scheduledWaitUs,
            cadence.lateUs, static_cast<unsigned>(site), strictGrid ? 1 : 0, useDuplicateWindow ? 1 : 0);
        HookLog(
            "FPS Limiter: Local timer cadence active (sync=%s, mode=%u, target=%d, effective=%d, site=%u, "
            "strictGrid=%d, dedupWindow=%d)",
            usingCaptureSync ? "capture" : "general", effectiveMode, targetFps, effectiveTargetFps,
            static_cast<unsigned>(site), strictGrid ? 1 : 0, useDuplicateWindow ? 1 : 0);
    }
    EmitLocalCadenceStats(cadence, presentTargetFps);

    // Record time Apply() returned so sequential duplicate presents
    // (e.g. DXVK Present+PresentEx) are deduped on the next call.
    nowQpc.QuadPart = ReadClock();
    lastApplyReturnQpc = nowQpc.QuadPart;
}
