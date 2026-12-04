#pragma once

// Out-of-line FpsLimiter member definitions for Apply()'s limiter-mode half: the
// AUTO fallback chain and its one decision line, the reset and single line of a
// mode transition, and the hand-off to an API-native driver backend. Included by
// fps_limiter.h after the class body; kept inline so the hot path is unchanged.
// The phases are ordered in fps_limiter_detail/apply.h and the values they hand
// over are fps_limiter_detail/apply_phases.h.

#include "hook/pacing/fps_limiter.h"

// The mode this call paces on: the AUTO chain's decision and its report, the
// availability check that demotes a native mode this system cannot serve, and
// the manual-limiter flag the Reflex limiter reads. Everything the later phases
// need leaves here as plain data in the returned plan.
inline ce::fps_limiter_detail::ApplyModePlan FpsLimiter::ResolveApplyLimiterMode(
    const ce::fps_limiter_detail::ApplyFrame& frame) {
    // =====================================================================
    // Resolve effective limiter mode (auto fallback chain)
    // =====================================================================
    // Auto: game-activated native pacing (Reflex) first; see
    // ce::limiter_mode_policy. API availability alone is not activation.
    const bool d3dReflexAvail = g_ReflexLimiter.IsAvailable();
    const bool nativeGamePacingActive =
        (d3dReflexAvail && g_ReflexLimiter.IsGameActivated()) || frame.externalNativeGameActive;
    uint32_t effectiveMode =
        ce::limiter_mode_policy::ResolveEffectiveLimiterMode(frame.configuredMode, nativeGamePacingActive);

    if (frame.configuredMode == LimiterModeValues::kAuto) {
        // One line per auto decision and constraint (capture/general/ceiling
        // each resolve their own auto), and again on every first activation.
        const uint32_t autoDecision = effectiveMode | (static_cast<uint32_t>(frame.usingCaptureSync ? 1 : 0) << 8) |
                                      (static_cast<uint32_t>(frame.usesDisplayVblankCeiling ? 1 : 0) << 9);
        if (autoDecision != lastLoggedAutoDecision_ || !loggedActive_) {
            lastLoggedAutoDecision_ = autoDecision;
            HookLog("FPS Limiter [AUTO]: sync=%s reflex=%s(%s) fg=%s -> selected=%s (%s)", frame.constraintName,
                    (d3dReflexAvail || frame.externalNativeGameActive) ? "avail" : "n/a",
                    nativeGamePacingActive ? "active" : "inactive", frame.fgActive ? "yes" : "no",
                    ce::limiter_mode_policy::LimiterModeName(effectiveMode),
                    ce::limiter_mode_policy::AutoLimiterModeReason(effectiveMode));
        }
    }

    // Validate: native modes require the respective DLL to be available.
    // In explicit mode, availability is sufficient (user override).
    // In auto mode, we already checked game activation above.
    // Fall back gracefully if the selected mode is not supported on this system.
    const bool externalNativeAvailable =
        effectiveMode == LimiterModeValues::kNative && frame.externalNativeCallbacks &&
        (frame.externalNativeGameActive || nativePacingBackend_.isAvailable(nativePacingBackend_.context));
    effectiveMode = ce::limiter_mode_policy::ResolveUnavailableNativeLimiterMode(
        effectiveMode, g_ReflexLimiter.IsAvailable() || externalNativeAvailable);
    resolvedLimiterMode_.store(effectiveMode, std::memory_order_relaxed);
    if (effectiveMode != LimiterModeValues::kNative) {
        loggedNativeFallback_ = false;
        ResetReflexSleepProgress();
    }

    const bool explicitReflexMode = frame.configuredMode == LimiterModeValues::kNative;
    g_ReflexLimiter.SetManualLimiterConfiguredOrActive(frame.limiterActive && explicitReflexMode);

    ce::fps_limiter_detail::ApplyModePlan mode;
    mode.effectiveMode = effectiveMode;
    mode.explicitReflexMode = explicitReflexMode;
    mode.externalNativeAvailable = externalNativeAvailable;
    mode.d3dReflexAvail = d3dReflexAvail;
    mode.nativeGamePacingActive = nativeGamePacingActive;
    return mode;
}

// What a mode or target change invalidates, and the one line that reports it:
// the cadence, admission, local stats and Reflex-pending state are dropped so a
// hot config reload applies on the next frame instead of riding stale state.
inline void FpsLimiter::NoteApplyModeTransition(const ce::fps_limiter_detail::ApplyFrame& frame,
                                                const ce::fps_limiter_detail::ApplyPacingPlan& plan,
                                                const ce::fps_limiter_detail::ApplyModePlan& mode) {
    // Log mode transitions - always log on first activation to confirm mode
    if (!loggedActive_ || lastTargetFps_ != plan.effectiveTargetFps || lastUsedCaptureSync_ != frame.usingCaptureSync ||
        lastEffectiveMode_ != mode.effectiveMode || lastFGActive_ != frame.fgActive ||
        lastFGMultiplier_ != frame.fgMultiplier || lastFGRuntimeSignaledActive_ != frame.fgRuntimeSignaledActive ||
        lastFGRuntimeSignaledMultiplier_ != frame.fgRuntimeSignaledMultiplier ||
        lastCadenceTargetFps_ != plan.cadenceTargetFps || lastCadenceScale_ != plan.cadenceScale ||
        lastNativeDriverTargetFps_ != plan.nativeDriverTargetFps ||
        lastCaptureOutputEquivalentFps_ != frame.captureOutputEquivalentFps ||
        lastGeneralConstraintFps_ != frame.generalTargetFps ||
        lastCaptureSourceFinalOutput_ != frame.captureSourceIsFinalOutput) {
        // Reset pacing cadence immediately when FPS or mode changes so hot
        // config reloads apply on the next frame instead of riding stale state.
        // The output-group ordinal was already re-based by the admission epoch
        // check above, before this callback classified.
        localTargetTime_ = 0;
        localIntervalFps_ = 0;
        localIntervalRemainder_ = 0;
        localFrameCount_ = 0;
        localStatsIntervalStart_ = 0;
        localStatsFrameCount_ = 0;
        localStatsWaitedFrames_ = 0;
        localStatsLateFrames_ = 0;
        localStatsResetFrames_ = 0;
        localStatsSkippedGridSlots_ = 0;
        localStatsLateUsSum_ = 0;
        localStatsMaxLateUs_ = 0;
        localStatsPreWaitSubmits_ = 0;
        localStatsPreWaitSubmitUsMax_ = 0;
        smartWaitWindow_ = {};
        lastApplyEntryQpc_ = 0;
        applyInterFrameSum_ = 0;
        applyInterFrameCount_ = 0;
        reflexPostPresentCadencePending_ = false;
        reflexPostPresentCaptureSync_ = false;
        reflexPostPresentSkipSleep_ = false;
        reflexPostPresentArmedLogged_ = false;
        externalNativePostPresentPending_ = false;

        const char* modeStr = ce::limiter_mode_policy::LimiterModeName(mode.effectiveMode);

        // Check if native API is actually available (not just selected)
        const char* availNote = "";
        if (mode.effectiveMode == LimiterModeValues::kNative && !g_ReflexLimiter.IsAvailable() &&
            !mode.externalNativeAvailable)
            availNote = " [API UNAVAILABLE - will fallback]";

        TraceLog("Apply: ACTIVE sync=%s limiter=%s target=%d effective=%d group=%d/%d fg=%d fgMult=%d "
                  "fgSignal=%d/%dx fgProof=%s driver=%d captureEq=%d general=%d captureSource=%s site=%u",
                  frame.constraintName, modeStr, frame.targetFps, plan.effectiveTargetFps, plan.cadenceTargetFps,
                  plan.cadenceScale, frame.fgActive ? 1 : 0, frame.fgMultiplier, frame.fgRuntimeSignaledActive ? 1 : 0,
                  frame.fgRuntimeSignaledMultiplier, frame.fgPacingProof, plan.nativeDriverTargetFps,
                  frame.captureOutputEquivalentFps, frame.generalTargetFps,
                  frame.captureSourceIsFinalOutput ? "final" : "base", static_cast<unsigned>(frame.site));
        HookLog(
            "FPS Limiter: Active (sync=%s, limiter=%s, target=%d, effective=%d, group=%d/%d, fg=%d/%dx, "
            "fgSignal=%d/%dx, fgProof=%s, driver=%d, capReq=%d, constraints=capture:%d/output general:%d "
            "vblankCeiling:%d, captureSource=%s, site=%u)%s",
            frame.constraintName, modeStr, frame.targetFps, plan.effectiveTargetFps, plan.cadenceTargetFps,
            plan.cadenceScale, frame.fgActive ? 1 : 0, frame.fgMultiplier, frame.fgRuntimeSignaledActive ? 1 : 0,
            frame.fgRuntimeSignaledMultiplier, frame.fgPacingProof, plan.nativeDriverTargetFps,
            frame.captureRequested ? 1 : 0, frame.captureOutputEquivalentFps, frame.generalTargetFps,
            frame.displayCeilingTargetFps,
            frame.captureSourceIsFinalOutput ? "final" : "base", static_cast<unsigned>(frame.site), availNote);
        loggedActive_ = true;
        lastTargetFps_ = plan.effectiveTargetFps;
        lastUsedCaptureSync_ = frame.usingCaptureSync;
        lastEffectiveMode_ = mode.effectiveMode;
        lastFGActive_ = frame.fgActive;
        lastFGMultiplier_ = frame.fgMultiplier;
        lastFGRuntimeSignaledActive_ = frame.fgRuntimeSignaledActive;
        lastFGRuntimeSignaledMultiplier_ = frame.fgRuntimeSignaledMultiplier;
        lastCadenceTargetFps_ = plan.cadenceTargetFps;
        lastCadenceScale_ = plan.cadenceScale;
        lastNativeDriverTargetFps_ = plan.nativeDriverTargetFps;
        lastCaptureOutputEquivalentFps_ = frame.captureOutputEquivalentFps;
        lastGeneralConstraintFps_ = frame.generalTargetFps;
        lastCaptureSourceFinalOutput_ = frame.captureSourceIsFinalOutput;
    }
}

// Leaves pacing to an API-native backend when the resolved mode selects one.
// kFinished is the return the inline code made once the backend accepted the
// target; the clear-on-failure path falls through with kContinue.
inline ce::fps_limiter_detail::ApplyPhaseOutcome FpsLimiter::TryHandOffToExternalNativePacing(
    const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
    const ce::fps_limiter_detail::ApplyModePlan& mode) {
    // =====================================================================
    // Native (Reflex) mode: delegate pacing to the driver's pipeline
    // =====================================================================
    if (mode.effectiveMode == LimiterModeValues::kNative && mode.externalNativeAvailable) {
        if (nativePacingBackend_.setTargetFps(nativePacingBackend_.context, plan.nativeDriverTargetFps)) {
            externalNativePostPresentPending_ = true;
            externalNativeTargetFps_ = plan.nativeDriverTargetFps;
            reflexLimiterActive_ = true;
            loggedNativeFallback_ = false;
            isActivelyLimiting_.store(false, std::memory_order_relaxed);
            lastActualWaitUs_ = 0;
            if (!externalNativeLoggedSuccess_) {
                const char* backendName = nativePacingBackend_.name ? nativePacingBackend_.name : "API-native";
                TraceLog("Apply: native backend armed name=%s target=%d", backendName, plan.nativeDriverTargetFps);
                HookLog("FPS Limiter: %s armed (target=%d fps, native driver pacing handoff)", backendName,
                        plan.nativeDriverTargetFps);
                externalNativeLoggedSuccess_ = true;
            }
            lastApplyReturnQpc = ReadClock();
            return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
        }
        // Do not leave an older persistent driver interval active while the
        // rational-timer path takes over after a native retarget failure.
        if (nativePacingBackend_.clear) {
            nativePacingBackend_.clear(nativePacingBackend_.context);
        }
        externalNativePostPresentPending_ = false;
        externalNativeTargetFps_ = 0;
        externalNativeLoggedSuccess_ = false;
    }
    return ce::fps_limiter_detail::ApplyPhaseOutcome::kContinue;
}
