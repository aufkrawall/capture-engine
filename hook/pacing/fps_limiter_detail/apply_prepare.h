#pragma once

// Out-of-line FpsLimiter member definitions for the entry half of Apply(): the
// per-call configuration snapshot and the inactive path. Included by
// fps_limiter.h after the class body; kept inline so the hot path is unchanged.
// The phases are ordered in fps_limiter_detail/apply.h and the values they hand
// over are fps_limiter_detail/apply_phases.h.

#include "hook/pacing/fps_limiter.h"

// Resolves everything one Apply() call needs before any admission or lock work:
// the shared-memory configuration, the one clock read, the frame-generation
// snapshot and the call site's target selection, all as plain data in `frame`.
// False means there is no shared memory to read, which is a return from Apply().
inline bool FpsLimiter::PrepareApplyFrame(ce::fps_limiter_policy::PresentSite site, bool allowPostPresentReflexCadence,
                                          fps_limiter_detail::ApplyFrame& frame) {
    frame.site = site;
    frame.allowPostPresentReflexCadence = allowPostPresentReflexCadence;
    // Only a site that observes every final presented output may own
    // multiplier-sized output-group admission and the output-domain cadence
    // grid; see ce::fps_limiter_policy::PresentSite.
    frame.finalOutputBoundary = site == ce::fps_limiter_policy::PresentSite::kFinalOutputBoundary;
    frame.interposerOutput = site == ce::fps_limiter_policy::PresentSite::kInterposerOutputPresent;
    SharedMemoryLayout* shm = nullptr;
    if (dbgShm) {
        shm = dbgShm;
    } else if (ipc) {
        shm = ipc->GetSharedMem();
    }

    if (!shm) {
        g_ReflexLimiter.SetManualLimiterConfiguredOrActive(false);
        applyTraceCount_++;
        if (applyTraceCount_ <= 3)
            TraceLog("Apply: no shm ipc=%p", (void*)ipc);
        return false;
    }

    if (qpcFrequency == 0) {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        qpcFrequency = freq.QuadPart;
    }
    frame.nowQpc = ReadClock();

    frame.captureRequested = shm->runtimeState.captureRequested.load(std::memory_order_acquire);
    frame.captureSyncEnabled = shm->fpsLimiter.GetCaptureSyncEnabled();
    frame.captureSyncMultiplier = shm->fpsLimiter.GetCaptureSyncMultiplier();
    frame.generalEnabled = shm->fpsLimiter.GetGeneralEnabled();
    frame.generalFps = shm->fpsLimiter.GetGeneralFps();
    frame.captureFps = shm->fpsLimiter.GetCaptureFps();
    frame.useVFR = shm->fpsLimiter.GetUseVFR();
    frame.captureSyncMode = shm->fpsLimiter.GetCaptureSyncLimiterMode();
    frame.generalMode = shm->fpsLimiter.GetGeneralLimiterMode();

    frame.externalNativeCallbacks =
        allowPostPresentReflexCadence && nativePacingBackend_.context && nativePacingBackend_.isAvailable &&
        nativePacingBackend_.setTargetFps && nativePacingBackend_.sleep;

    // One detection snapshot drives constraint arbitration, multiplier math,
    // and the driver interval so they cannot disagree about the FG runtime.
    frame.fgRuntimeMode = g_FGCompat.GetRuntimeMode();
    frame.fgRuntimeSignaledActive = ce::fg_runtime::IsRuntimeFGActive(frame.fgRuntimeMode);
    frame.fgRuntimeSignaledMultiplier = frame.fgRuntimeSignaledActive ? g_FGCompat.GetFGMultiplier() : 1;
    if (frame.fgRuntimeSignaledActive && frame.fgRuntimeSignaledMultiplier < 2)
        frame.fgRuntimeSignaledMultiplier = 2;
    if (frame.fgRuntimeSignaledMultiplier > kMaxDLSSFGMultiplier)
        frame.fgRuntimeSignaledMultiplier = kMaxDLSSFGMultiplier;
    // The external backend's activity query may take its own synchronization
    // lock. It is needed for AUTO mode and as DLSS-FG production evidence,
    // but basic/manual D3D paths should not pay for it on every Present.
    const bool autoNativePacingMayBeSelected =
        (frame.captureRequested && frame.captureSyncEnabled && frame.captureFps > 0 && !frame.useVFR &&
         frame.captureSyncMode == LimiterModeValues::kAuto) ||
        (frame.generalEnabled && frame.generalFps > 0 && frame.generalMode == LimiterModeValues::kAuto);
    const bool externalNativeGameActivityQuery =
        nativePacingBackend_.context && nativePacingBackend_.isGameActive &&
        ((frame.fgRuntimeSignaledActive && frame.fgRuntimeMode == ce::fg_runtime::RuntimeMode::kDLSSFG) ||
         autoNativePacingMayBeSelected);
    frame.externalNativeGameActive =
        externalNativeGameActivityQuery && nativePacingBackend_.isGameActive(nativePacingBackend_.context);
    frame.recentD3DGameSleep = g_ReflexLimiter.IsGameActivated() && g_ReflexLimiter.HasRecentGameSleep(500);
    frame.dlssgGenerationIdle = frame.fgRuntimeSignaledActive &&
                                frame.fgRuntimeMode == ce::fg_runtime::RuntimeMode::kDLSSFG &&
                                g_FGCompat.IsDLSSGGenerationIdle();
    frame.fgActive = ce::fps_limiter_policy::IsFrameGenerationProducingForPacing(
        frame.fgRuntimeMode, frame.fgRuntimeSignaledActive, frame.recentD3DGameSleep, frame.externalNativeGameActive,
        frame.dlssgGenerationIdle);
    frame.fgMultiplier = frame.fgActive ? frame.fgRuntimeSignaledMultiplier : 1;
    frame.fgPacingProof = !frame.fgRuntimeSignaledActive   ? "inactive"
                          : frame.fgRuntimeMode != ce::fg_runtime::RuntimeMode::kDLSSFG
                              ? "runtime"
                          : frame.dlssgGenerationIdle      ? "dlss-g-idle"
                          : frame.recentD3DGameSleep       ? "d3d-sleep"
                          : frame.externalNativeGameActive ? "api-native-sleep"
                                                           : "pending";

    frame.injectVideoCaptureRequested = shm->InjectVideoWantedFrom(GetCurrentProcessId());
    frame.injectFinalOutputAvailable = ResolveInjectFinalOutputForSite(site);
    const auto targetSelection = ce::fps_limiter_policy::ResolveLimiterTargetSelection(
        frame.captureRequested, frame.captureSyncEnabled, frame.captureFps, frame.captureSyncMultiplier, frame.useVFR,
        frame.generalEnabled, frame.generalFps, frame.fgActive, frame.fgMultiplier, frame.injectVideoCaptureRequested,
        frame.injectFinalOutputAvailable, displayVblankCeilingFps_.load(std::memory_order_acquire));
    frame.limiterActive = targetSelection.IsActive();
    frame.targetFps = targetSelection.targetFps;
    frame.usingCaptureSync = targetSelection.UsesCaptureSync();
    frame.usesDisplayVblankCeiling = targetSelection.UsesDisplayVblankCeiling();
    frame.captureSourceIsFinalOutput = targetSelection.captureSourceIsFinalOutput;
    frame.captureOutputEquivalentFps = targetSelection.captureOutputEquivalentFps;
    frame.generalTargetFps = targetSelection.generalTargetFps;
    frame.displayCeilingTargetFps = targetSelection.displayCeilingTargetFps;
    // The ceiling is a bound, not a configured limiter, so it carries no mode
    // of its own: AUTO hands it to the driver's own frame-generation-aware
    // interval where one is active and falls back to CE's cadence otherwise.
    frame.configuredMode = ce::limiter_mode_policy::ResolveConfiguredLimiterMode(
        frame.usingCaptureSync, frame.usesDisplayVblankCeiling, frame.captureSyncMode, frame.generalMode);
    frame.constraintName = frame.usingCaptureSync           ? "capture"
                           : frame.usesDisplayVblankCeiling ? "vblank-ceiling"
                                                            : "general";
    return true;
}

// The inactive path: from here down, nothing paces, so every piece of state an
// earlier active Apply() left behind is released and the transition is logged
// once. Returns kFinished, which is the return the inline code made.
inline fps_limiter_detail::ApplyPhaseOutcome FpsLimiter::ApplyInactivePhase(
    const fps_limiter_detail::ApplyFrame& frame) {
    if (!frame.limiterActive) {
        // The cadence lock serializes this cleanup against a concurrent owner
        // that may still be inside its final wait; the branch is rare (config
        // transitions) and every reset in it is idempotent.
        std::lock_guard<std::mutex> cadenceLock(cadenceMutex_);
        isActivelyLimiting_.store(false, std::memory_order_relaxed);
        g_ReflexLimiter.SetManualLimiterConfiguredOrActive(false);
        lastActualWaitUs_ = 0;
        loggedNativeFallback_ = false;
        ResetFrontLoadedPacingState();
        ResetReflexNativePacingState();
        // Release timer resolution if we had it set
        {
            std::lock_guard<std::mutex> lock(timerStateMutex_);
            if (timerResolutionSet) {
                if (s_TimerResolutionRefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    timeEndPeriod(1);
                }
                timerResolutionSet = false;
            }
        }
        // Reset local limiter state when inactive. The output-group ordinal
        // resets too so re-activation cannot inherit a partial group.
        {
            std::lock_guard<std::mutex> admissionLock(admissionMutex_);
            if (groupAdmission_.Reset()) {
                groupAdmissionResetCount_.fetch_add(1, std::memory_order_relaxed);
            }
            interposerGroups_.Reset();
        }
        interposerSchedule_.Clear();
        if (localTargetTime_ != 0) {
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
        }
        if (!loggedInactive_) {
            TraceLog("Apply: INACTIVE capReq=%d capSync=%d genEn=%d genFps=%d capFps=%d vfr=%d",
                     frame.captureRequested ? 1 : 0, frame.captureSyncEnabled ? 1 : 0, frame.generalEnabled ? 1 : 0,
                     frame.generalFps, frame.captureFps, frame.useVFR ? 1 : 0);
            HookLog(
                "FPS Limiter: Inactive (general_enabled=%d, generalFps=%d, "
                "captureSync=%d, captureRequested=%d, useVFR=%d)",
                frame.generalEnabled ? 1 : 0, frame.generalFps, frame.captureSyncEnabled ? 1 : 0,
                frame.captureRequested ? 1 : 0, frame.useVFR ? 1 : 0);
            loggedInactive_ = true;
        }
        loggedActive_ = false;
        return fps_limiter_detail::ApplyPhaseOutcome::kFinished;
    }
    return fps_limiter_detail::ApplyPhaseOutcome::kContinue;
}
