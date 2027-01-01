#pragma once

// Out-of-line FpsLimiter member definitions: the coordinator of Apply(). It owns
// the forecast scope, the runtime-input pass and the phase order, while each
// phase keeps its state in its own fps_limiter_detail/apply_*.h. Included by
// fps_limiter.h after the class body; kept inline so the hot path is unchanged.

#include "hook/pacing/application_present_pacing.h"
#include "hook/pacing/fps_limiter.h"

inline void FpsLimiter::Apply(bool allowPostPresentReflexCadence, ce::fps_limiter_policy::PresentSite site) {
    ce::application_present_pacing::NoteLimiterApply();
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
    fps_limiter_detail::ApplyFrame frame;
    if (!PrepareApplyFrame(site, allowPostPresentReflexCadence, frame)) {
        return;
    }
    if (ApplyInactivePhase(frame) == fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }
    loggedInactive_ = false;  // Reset so transitions back to inactive are logged

    // The cadence plan this call paces on and the output group it classifies
    // into; see fps_limiter_detail/apply_admission.h.
    const auto plan = ResolveApplyPacingPlan(frame);
    uint32_t interposerOutputIndex = 0;
    if (AdmitApplyOutputGroup(frame, plan, interposerOutputIndex) ==
        fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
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
        fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }
    RecheckNativePacingApis();

    // The limiter mode this call resolves to, its transition line and the
    // API-native hand-off; see fps_limiter_detail/apply_mode.h.
    const fps_limiter_detail::ApplyModePlan mode = ResolveApplyLimiterMode(frame);
    NoteApplyModeTransition(frame, plan, mode);
    if (TryHandOffToExternalNativePacing(plan, mode) ==
        fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }

    // The Reflex phase and its own fallbacks; see fps_limiter_detail/apply_reflex.h.
    if (RunApplyReflexPhase(frame, plan, mode) == fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }

    // The timer phase and the release it settles; see fps_limiter_detail/apply_timer_cadence.h.
    RunApplyTimerCadence(frame, plan, mode.effectiveMode, strictGrid,
                         useDuplicateWindow, releaseForecastScope);
}
