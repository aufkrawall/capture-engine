#pragma once

// Out-of-line FpsLimiter member definitions. Included by fps_limiter.h
// after the class body; kept inline so the hot path is unchanged.

#include "common/logging/log_meter.h"
#include "hook/pacing/fps_limiter.h"

inline void FpsLimiter::Apply(bool allowPostPresentReflexCadence, ce::fps_limiter_policy::PresentSite site) {
    // Settles the pre-limiter capture's stamp claim on every path; see fps_limiter_detail/release_forecast.h.
    ReleaseForecastScope releaseForecastScope(*this);
    // Only a site that observes every final presented output may own
    // multiplier-sized output-group admission and the output-domain cadence
    // grid; see ce::fps_limiter_policy::PresentSite.
    const bool finalOutputBoundary = site == ce::fps_limiter_policy::PresentSite::kFinalOutputBoundary;
    const bool interposerOutput = site == ce::fps_limiter_policy::PresentSite::kInterposerOutputPresent;
    if (PassBecauseRuntimeInputOwnsPacing(site, allowPostPresentReflexCadence)) {
        return;
    }
    if (allowPostPresentReflexCadence) {
        postPresentOwnerThreadId_.store(GetCurrentThreadId(), std::memory_order_release);
    }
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
        return;
    }

    if (qpcFrequency == 0) {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        qpcFrequency = freq.QuadPart;
    }
    LARGE_INTEGER nowQpc;
    nowQpc.QuadPart = ReadClock();

    bool captureRequested = shm->runtimeState.captureRequested.load(std::memory_order_acquire);
    bool captureSyncEnabled = shm->fpsLimiter.GetCaptureSyncEnabled();
    int captureSyncMultiplier = shm->fpsLimiter.GetCaptureSyncMultiplier();
    bool generalEnabled = shm->fpsLimiter.GetGeneralEnabled();
    int generalFps = shm->fpsLimiter.GetGeneralFps();
    int captureFps = shm->fpsLimiter.GetCaptureFps();
    bool useVFR = shm->fpsLimiter.GetUseVFR();
    uint32_t captureSyncMode = shm->fpsLimiter.GetCaptureSyncLimiterMode();
    uint32_t generalMode = shm->fpsLimiter.GetGeneralLimiterMode();

    const bool externalNativeCallbacks =
        allowPostPresentReflexCadence && nativePacingBackend_.context && nativePacingBackend_.isAvailable &&
        nativePacingBackend_.setTargetFps && nativePacingBackend_.sleep;


    // One detection snapshot drives constraint arbitration, multiplier math,
    // and the driver interval so they cannot disagree about the FG runtime.
    const ce::fg_runtime::RuntimeMode fgRuntimeMode = g_FGCompat.GetRuntimeMode();
    const bool fgRuntimeSignaledActive = ce::fg_runtime::IsRuntimeFGActive(fgRuntimeMode);
    int fgRuntimeSignaledMultiplier = fgRuntimeSignaledActive ? g_FGCompat.GetFGMultiplier() : 1;
    if (fgRuntimeSignaledActive && fgRuntimeSignaledMultiplier < 2)
        fgRuntimeSignaledMultiplier = 2;
    if (fgRuntimeSignaledMultiplier > 4)
        fgRuntimeSignaledMultiplier = 4;
    // The external backend's activity query may take its own synchronization
    // lock. It is needed for AUTO mode and as DLSS-FG production evidence,
    // but basic/manual D3D paths should not pay for it on every Present.
    const bool autoNativePacingMayBeSelected =
        (captureRequested && captureSyncEnabled && captureFps > 0 && !useVFR &&
         captureSyncMode == LimiterModeValues::kAuto) ||
        (generalEnabled && generalFps > 0 && generalMode == LimiterModeValues::kAuto);
    const bool externalNativeGameActivityQuery =
        nativePacingBackend_.context && nativePacingBackend_.isGameActive &&
        ((fgRuntimeSignaledActive && fgRuntimeMode == ce::fg_runtime::RuntimeMode::kDLSSFG) ||
         autoNativePacingMayBeSelected);
    const bool externalNativeGameActive =
        externalNativeGameActivityQuery &&
        nativePacingBackend_.isGameActive(nativePacingBackend_.context);
    const bool recentD3DGameSleep =
        g_ReflexLimiter.IsGameActivated() && g_ReflexLimiter.HasRecentGameSleep(500);
    const bool dlssgGenerationIdle = fgRuntimeSignaledActive &&
                                     fgRuntimeMode == ce::fg_runtime::RuntimeMode::kDLSSFG &&
                                     g_FGCompat.IsDLSSGGenerationIdle();
    const bool fgActive = ce::fps_limiter_policy::IsFrameGenerationProducingForPacing(
        fgRuntimeMode, fgRuntimeSignaledActive, recentD3DGameSleep, externalNativeGameActive, dlssgGenerationIdle);
    const int fgMultiplier = fgActive ? fgRuntimeSignaledMultiplier : 1;
    const char* fgPacingProof = !fgRuntimeSignaledActive            ? "inactive"
                                : fgRuntimeMode != ce::fg_runtime::RuntimeMode::kDLSSFG
                                    ? "runtime"
                                : dlssgGenerationIdle ? "dlss-g-idle"
                                : recentD3DGameSleep ? "d3d-sleep"
                                : externalNativeGameActive ? "api-native-sleep"
                                                           : "pending";

    const bool injectVideoCaptureRequested = shm->runtimeState.IsInjectVideoCaptureRequested();
    const bool injectFinalOutputAvailable = ResolveInjectFinalOutputForSite(site);
    const auto targetSelection = ce::fps_limiter_policy::ResolveLimiterTargetSelection(
        captureRequested, captureSyncEnabled, captureFps, captureSyncMultiplier, useVFR,
        generalEnabled, generalFps, fgActive, fgMultiplier, injectVideoCaptureRequested,
        injectFinalOutputAvailable, displayVblankCeilingFps_.load(std::memory_order_acquire));
    const bool limiterActive = targetSelection.IsActive();
    const int targetFps = targetSelection.targetFps;
    const bool usingCaptureSync = targetSelection.UsesCaptureSync();
    // The ceiling is a bound, not a configured limiter, so it carries no mode
    // of its own: AUTO hands it to the driver's own frame-generation-aware
    // interval where one is active and falls back to CE's cadence otherwise.
    const uint32_t configuredMode = ce::limiter_mode_policy::ResolveConfiguredLimiterMode(
        usingCaptureSync, targetSelection.UsesDisplayVblankCeiling(), captureSyncMode, generalMode);
    const char* constraintName = usingCaptureSync                              ? "capture"
                                 : targetSelection.UsesDisplayVblankCeiling() ? "vblank-ceiling"
                                                                              : "general";

    if (!limiterActive) {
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
                     captureRequested ? 1 : 0, captureSyncEnabled ? 1 : 0, generalEnabled ? 1 : 0, generalFps,
                     captureFps, useVFR ? 1 : 0);
            HookLog(
                "FPS Limiter: Inactive (general_enabled=%d, generalFps=%d, "
                "captureSync=%d, captureRequested=%d, useVFR=%d)",
                generalEnabled ? 1 : 0, generalFps, captureSyncEnabled ? 1 : 0, captureRequested ? 1 : 0,
                useVFR ? 1 : 0);
            loggedInactive_ = true;
        }
        loggedActive_ = false;
        return;
    }
    loggedInactive_ = false;  // Reset so transitions back to inactive are logged

    // =====================================================================
    // FG-aware target adjustment and the output-group cadence grid.
    // When FG is active, the output frame rate is fgMultiplier x base rate.
    // Real final-boundary call sites pace whole output groups on an exact
    // rational grid: interval = QPC_frequency * cadenceScale / configured
    // output target. A 130 fps cap with 3x FG therefore paces 43.333... groups
    // per second without drift instead of flooring to 43 (129 output fps).
    // Non-boundary call sites keep the floored base-frame target and legacy
    // dedup semantics.
    // =====================================================================
    const bool scaleForFrameGeneration = ce::fps_limiter_policy::ShouldScaleTargetForFrameGeneration(
        usingCaptureSync, injectVideoCaptureRequested, injectFinalOutputAvailable);
    int effectiveTargetFps = ce::fps_limiter_policy::ResolveFrameGenerationBaseTarget(
        targetFps, fgActive, fgMultiplier, scaleForFrameGeneration);
    const auto cadencePlan = ce::fps_limiter_policy::ResolveLocalCadencePlan(
        targetFps, effectiveTargetFps, fgActive, fgMultiplier, scaleForFrameGeneration, site);
    const int cadenceScale = cadencePlan.presentCadenceScale;
    const int cadenceTargetFps = cadencePlan.presentCadenceTargetFps;
    int presentTargetFps = cadencePlan.presentTargetFps;
    // A driver-owned low-latency interval that already accounts for NVIDIA's
    // generated frames takes the OUTPUT rate, never the FG-divided base target
    // CE's own cadence paces on - see ResolveNativeDriverPacingTargetFps().
    const int nativeDriverTargetFps = ce::fps_limiter_policy::ResolveNativeDriverPacingTargetFps(
        targetFps, effectiveTargetFps, fgActive, fgMultiplier, scaleForFrameGeneration,
        ce::fps_limiter_policy::DriverLowLatencyIntervalCoversGeneratedFrames(fgRuntimeMode));

    // Admission epoch: any change of the configuration that shapes the output
    // groups (limiter activity, capture source, FG state, multiplier, cadence
    // grid) re-bases the ordinal BEFORE the next classification. That way the
    // first callback of a new configuration owns a clean cadence slot, and a
    // reset can never discard the group the current callback just opened.
    const uint32_t admissionKey = (limiterActive ? 1u : 0u) | (usingCaptureSync ? 2u : 0u) |
                                  (fgActive ? 4u : 0u) | (finalOutputBoundary ? 8u : 0u) |
                                  (static_cast<uint32_t>(fgMultiplier & 0x7) << 4) |
                                  (static_cast<uint32_t>(std::clamp(cadenceTargetFps, 0, 0xFFFF)) << 7) |
                                  (static_cast<uint32_t>(std::clamp(cadenceScale, 0, 0x7)) << 23);
    uint32_t interposerOutputIndex = 0;
    {
        std::lock_guard<std::mutex> admissionLock(admissionMutex_);
        if (admissionKey != lastAdmissionKey_) {
            lastAdmissionKey_ = admissionKey;
            if (groupAdmission_.Reset()) {
                groupAdmissionResetCount_.fetch_add(1, std::memory_order_relaxed);
            }
            interposerGroups_.Reset();
        }
        if (interposerOutput) {
            boundaryCallbackCount_.fetch_add(1, std::memory_order_relaxed);
            interposerOutputIndex = interposerGroups_.Next(
                GetCurrentThreadId(),
                ce::fps_limiter_policy::ResolveOutputGroupAdmissionMultiplier(fgActive, fgMultiplier));
            (interposerOutputIndex > 0 ? generatedSlotPassCount_ : pacedGroupCount_)
                .fetch_add(1, std::memory_order_relaxed);
        }
        // Real final-boundary call sites classify every callback into a
        // multiplier-sized output group BEFORE any locking: exactly one
        // callback per group owns a cadence slot, the remaining FG
        // multiplier-1 callbacks are the generated outputs of that already
        // admitted group and pass without their own wait. Classification is a
        // pure ordinal under a short admission mutex (never held across a
        // wait), never a time window, so a next real group arriving inside the
        // legacy dedup window cannot be confused with generated spillover -
        // the escape that let Portal RTX admit whole unpaced groups and run
        // ~146 fps against a 130 cap.
        if (finalOutputBoundary) {
            boundaryCallbackCount_.fetch_add(1, std::memory_order_relaxed);
            if (groupAdmission_.Classify(ce::fps_limiter_policy::ResolveOutputGroupAdmissionMultiplier(
                    fgActive, fgMultiplier)) ==
                ce::fps_limiter_policy::OutputGroupAdmission::Decision::kPassGeneratedSlot) {
                generatedSlotPassCount_.fetch_add(1, std::memory_order_relaxed);
                lastActualWaitUs_ = 0;
                return;
            }
            pacedGroupCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (interposerOutputIndex > 0) {
        SpaceInterposerOutput(interposerOutputIndex);
        return;
    }

    // Strict grid pacing: every paced present must be gated by the cadence
    // grid, even when another present thread is currently inside the cadence.
    // Blocking on the cadence lock serializes concurrent present streams so
    // each group owner gets its own grid slot (one present per target
    // interval), instead of letting the later present skip the wait and reach
    // the swapchain unpaced. The legacy try-lock path keeps its non-blocking
    // behavior for call sites whose second call is a duplicate of the same
    // frame (DXVK Present+PresentEx). A swapchain acquire is never such a
    // call site - one acquire is one frame - so it takes the strict path.
    const bool strictGrid = ce::fps_limiter_policy::ShouldGateEveryApplyOnCadenceGrid(site, fgActive);
    const bool useDuplicateWindow = ce::fps_limiter_policy::ShouldUseDuplicatePresentWindow(site, fgActive);
    std::unique_lock<std::mutex> cadenceLock(cadenceMutex_, std::defer_lock);
    if (strictGrid) {
        LARGE_INTEGER lockStart, lockEnd, lockFreq;
        lockStart.QuadPart = ReadClock();
        cadenceLock.lock();
        lockEnd.QuadPart = ReadClock();
        QueryPerformanceFrequency(&lockFreq);
        const int64_t lockWaitUs = ((lockEnd.QuadPart - lockStart.QuadPart) * 1000000) / lockFreq.QuadPart;
        if (lockWaitUs > 500) {
            ++strictGridContendedWaits_;
            if (strictGridContendedWaits_ <= 3 || (strictGridContendedWaits_ % 600) == 0) {
                TraceLog("Apply: STRICT grid serialized concurrent present lockWaitUs=%lld count=%u", lockWaitUs,
                         strictGridContendedWaits_);
                HookLog("FPS Limiter: strict grid serialized a concurrent present (lockWaitUs=%lld, count=%u)",
                        lockWaitUs, strictGridContendedWaits_);
            }
        }
    } else if (!cadenceLock.try_lock()) {
        concurrentApplySkips_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (interposerOutput) {
        interposerSchedule_.Clear(GetCurrentThreadId());  // this group's slots exist only if the timer path below arms them
    }

    // Dedup guard: DXVK fires Present+PresentEx per render frame. The second call
    // arrives within ~1ms. Skip if called within 2ms of the previous return.
    // BUT: when the FPS limiter is active and ALLOW_TEARING disables vsync,
    // frames arrive very fast (1-2ms) and dedup would skip legitimate frames.
    // Only apply dedup when the limiter is NOT active. Neither dedup path is
    // reachable from a swapchain acquire: see ShouldUseDuplicatePresentWindow.
    if (!isActivelyLimiting_.load(std::memory_order_relaxed) && useDuplicateWindow) {
        const int64_t kDedupTicks = qpcFrequency / 500;  // 2ms
        if (lastApplyReturnQpc != 0 && (nowQpc.QuadPart - lastApplyReturnQpc) < kDedupTicks) {
            applyDedupCount_++;
            lastActualWaitUs_ = 0;
            return;
        }
    }

    // Periodically check for native low-latency APIs (Reflex).
    // Games may load these dynamically (e.g., user enables Reflex in settings).
    // Re-check every ~250ms (15 frames at 60fps) to catch late-loaded APIs
    // and in-game Reflex toggles faster.
    nativeApiRecheckCounter_++;
    if (nativeApiRecheckCounter_ >= 15) {
        nativeApiRecheckCounter_ = 0;
        bool reflexWasAvailable = g_ReflexLimiter.IsAvailable();
        g_ReflexLimiter.Init();
        bool reflexNowAvailable = g_ReflexLimiter.IsAvailable();
        if (!reflexWasAvailable && reflexNowAvailable) {
            HookLogImportant("FPS Limiter: Reflex became available (nvapi64.dll loaded late)");
        }
    }

    // =====================================================================
    // Resolve effective limiter mode (auto fallback chain)
    // =====================================================================
    // Auto: game-activated native pacing (Reflex) first; see
    // ce::limiter_mode_policy. API availability alone is not activation.
    const bool d3dReflexAvail = g_ReflexLimiter.IsAvailable();
    const bool nativeGamePacingActive =
        (d3dReflexAvail && g_ReflexLimiter.IsGameActivated()) || externalNativeGameActive;
    uint32_t effectiveMode =
        ce::limiter_mode_policy::ResolveEffectiveLimiterMode(configuredMode, nativeGamePacingActive);

    if (configuredMode == LimiterModeValues::kAuto) {
        // One line per auto decision and constraint (capture/general/ceiling
        // each resolve their own auto), and again on every first activation.
        const uint32_t autoDecision = effectiveMode | (static_cast<uint32_t>(usingCaptureSync ? 1 : 0) << 8) |
                                      (static_cast<uint32_t>(targetSelection.UsesDisplayVblankCeiling() ? 1 : 0) << 9);
        if (autoDecision != lastLoggedAutoDecision_ || !loggedActive_) {
            lastLoggedAutoDecision_ = autoDecision;
            HookLog("FPS Limiter [AUTO]: sync=%s reflex=%s(%s) fg=%s -> selected=%s (%s)", constraintName,
                    (d3dReflexAvail || externalNativeGameActive) ? "avail" : "n/a",
                    nativeGamePacingActive ? "active" : "inactive", fgActive ? "yes" : "no",
                    ce::limiter_mode_policy::LimiterModeName(effectiveMode),
                    ce::limiter_mode_policy::AutoLimiterModeReason(effectiveMode));
        }
    }

    // Validate: native modes require the respective DLL to be available.
    // In explicit mode, availability is sufficient (user override).
    // In auto mode, we already checked game activation above.
    // Fall back gracefully if the selected mode is not supported on this system.
    const bool externalNativeAvailable =
        effectiveMode == LimiterModeValues::kNative && externalNativeCallbacks &&
        (externalNativeGameActive || nativePacingBackend_.isAvailable(nativePacingBackend_.context));
    effectiveMode = ce::limiter_mode_policy::ResolveUnavailableNativeLimiterMode(
        effectiveMode, g_ReflexLimiter.IsAvailable() || externalNativeAvailable);
    resolvedLimiterMode_.store(effectiveMode, std::memory_order_relaxed);
    if (effectiveMode != LimiterModeValues::kNative) {
        loggedNativeFallback_ = false;
        ResetReflexSleepProgress();
    }

    const bool explicitReflexMode = configuredMode == LimiterModeValues::kNative;
    g_ReflexLimiter.SetManualLimiterConfiguredOrActive(limiterActive && explicitReflexMode);

    // Log mode transitions - always log on first activation to confirm mode
    if (!loggedActive_ || lastTargetFps_ != effectiveTargetFps || lastUsedCaptureSync_ != usingCaptureSync ||
        lastEffectiveMode_ != effectiveMode || lastFGActive_ != fgActive || lastFGMultiplier_ != fgMultiplier ||
        lastFGRuntimeSignaledActive_ != fgRuntimeSignaledActive ||
        lastFGRuntimeSignaledMultiplier_ != fgRuntimeSignaledMultiplier ||
        lastCadenceTargetFps_ != cadenceTargetFps || lastCadenceScale_ != cadenceScale ||
        lastNativeDriverTargetFps_ != nativeDriverTargetFps ||
        lastCaptureOutputEquivalentFps_ != targetSelection.captureOutputEquivalentFps ||
        lastGeneralConstraintFps_ != targetSelection.generalTargetFps ||
        lastCaptureSourceFinalOutput_ != targetSelection.captureSourceIsFinalOutput) {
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

        const char* modeStr = ce::limiter_mode_policy::LimiterModeName(effectiveMode);

        // Check if native API is actually available (not just selected)
        const char* availNote = "";
        if (effectiveMode == LimiterModeValues::kNative && !g_ReflexLimiter.IsAvailable() &&
            !externalNativeAvailable)
            availNote = " [API UNAVAILABLE - will fallback]";

        TraceLog("Apply: ACTIVE sync=%s limiter=%s target=%d effective=%d group=%d/%d fg=%d fgMult=%d "
                  "fgSignal=%d/%dx fgProof=%s driver=%d captureEq=%d general=%d captureSource=%s site=%u",
                  constraintName, modeStr, targetFps, effectiveTargetFps, cadenceTargetFps,
                  cadenceScale, fgActive ? 1 : 0, fgMultiplier, fgRuntimeSignaledActive ? 1 : 0,
                  fgRuntimeSignaledMultiplier, fgPacingProof, nativeDriverTargetFps,
                  targetSelection.captureOutputEquivalentFps, targetSelection.generalTargetFps,
                  targetSelection.captureSourceIsFinalOutput ? "final" : "base", static_cast<unsigned>(site));
        HookLog(
            "FPS Limiter: Active (sync=%s, limiter=%s, target=%d, effective=%d, group=%d/%d, fg=%d/%dx, "
            "fgSignal=%d/%dx, fgProof=%s, driver=%d, capReq=%d, constraints=capture:%d/output general:%d "
            "vblankCeiling:%d, captureSource=%s, site=%u)%s",
            constraintName, modeStr, targetFps, effectiveTargetFps, cadenceTargetFps,
            cadenceScale, fgActive ? 1 : 0, fgMultiplier, fgRuntimeSignaledActive ? 1 : 0,
            fgRuntimeSignaledMultiplier, fgPacingProof, nativeDriverTargetFps, captureRequested ? 1 : 0,
            targetSelection.captureOutputEquivalentFps, targetSelection.generalTargetFps,
            targetSelection.displayCeilingTargetFps,
            targetSelection.captureSourceIsFinalOutput ? "final" : "base", static_cast<unsigned>(site), availNote);
        loggedActive_ = true;
        lastTargetFps_ = effectiveTargetFps;
        lastUsedCaptureSync_ = usingCaptureSync;
        lastEffectiveMode_ = effectiveMode;
        lastFGActive_ = fgActive;
        lastFGMultiplier_ = fgMultiplier;
        lastFGRuntimeSignaledActive_ = fgRuntimeSignaledActive;
        lastFGRuntimeSignaledMultiplier_ = fgRuntimeSignaledMultiplier;
        lastCadenceTargetFps_ = cadenceTargetFps;
        lastCadenceScale_ = cadenceScale;
        lastNativeDriverTargetFps_ = nativeDriverTargetFps;
        lastCaptureOutputEquivalentFps_ = targetSelection.captureOutputEquivalentFps;
        lastGeneralConstraintFps_ = targetSelection.generalTargetFps;
        lastCaptureSourceFinalOutput_ = targetSelection.captureSourceIsFinalOutput;
    }

    // =====================================================================
    // Native (Reflex) mode: delegate pacing to the driver's pipeline
    // =====================================================================
    if (effectiveMode == LimiterModeValues::kNative && externalNativeAvailable) {
        if (nativePacingBackend_.setTargetFps(nativePacingBackend_.context, nativeDriverTargetFps)) {
            externalNativePostPresentPending_ = true;
            externalNativeTargetFps_ = nativeDriverTargetFps;
            reflexLimiterActive_ = true;
            loggedNativeFallback_ = false;
            isActivelyLimiting_.store(false, std::memory_order_relaxed);
            lastActualWaitUs_ = 0;
            if (!externalNativeLoggedSuccess_) {
                const char* backendName = nativePacingBackend_.name ? nativePacingBackend_.name : "API-native";
                TraceLog("Apply: native backend armed name=%s target=%d", backendName, nativeDriverTargetFps);
                HookLog("FPS Limiter: %s armed (target=%d fps, native driver pacing handoff)", backendName,
                        nativeDriverTargetFps);
                externalNativeLoggedSuccess_ = true;
            }
            lastApplyReturnQpc = ReadClock();
            return;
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

    if (effectiveMode == LimiterModeValues::kNative && g_ReflexLimiter.IsAvailable()) {
        // Lazy init: provide device from HookContext if not yet set.
        // Direct3D 12 only. Its device is published where the device is created
        // (hook/d3d12/dx12_hook_helpers.cpp). The Direct3D 11 half that stood here could never run -
        // ctx->graphicsData.dx11.device is written nowhere in this tree (GraphicsContextData is a
        // union; only dx12.device is written) and ActiveGraphicsAPI::DX11 is assigned nowhere - and it
        // ran after the DXGI limiter stage's supply, so the day that field is filled it would silently
        // replace the presenting device with an unprobed, non-presenting one. Removed, not disarmed.
        if (!reflexDeviceProvided_) {
            auto* ctx = ce::GetHookContext();
            if (ctx) {
                IUnknown* dev = nullptr;
                if (ctx->activeAPI == ce::ActiveGraphicsAPI::DX12) {
                    dev = static_cast<IUnknown*>(ctx->graphicsData.dx12.device);
                }
                if (dev) {
                    g_ReflexLimiter.SetDevice(dev);
                    reflexDeviceProvided_ = true;
                }
            }
        }

        g_ReflexLimiter.SetTargetFps(ce::fps_limiter_policy::ResolveIdleGenerationDriverTargetFps(
            nativeDriverTargetFps, dlssgGenerationIdle, fgRuntimeSignaledMultiplier,
            ce::fps_limiter_policy::DriverLowLatencyIntervalCoversGeneratedFrames(fgRuntimeMode)));
        const bool gameSleepObserved = g_ReflexLimiter.HasObservedGameSleep();
        uint32_t reflexSleepGraceMs = 50;
        if (effectiveTargetFps > 0) {
            uint32_t frameTimeMs = static_cast<uint32_t>(1000 / effectiveTargetFps);
            if (frameTimeMs == 0) {
                frameTimeMs = 1;
            }
            const uint32_t dynamicGraceMs = frameTimeMs * 3;
            if (dynamicGraceMs > reflexSleepGraceMs) {
                reflexSleepGraceMs = dynamicGraceMs;
            }
            if (reflexSleepGraceMs > 250) {
                reflexSleepGraceMs = 250;
            }
        }
        const bool gameSleepRecent = g_ReflexLimiter.HasRecentGameSleep(reflexSleepGraceMs);
        const bool gameActivated = g_ReflexLimiter.IsGameActivated();
        // Warmup progress is judged per game frame: one Sleep covers every
        // evaluation one game frame can produce at this site.
        const auto sleepProgress = ObserveReflexSleepProgress(
            gameSleepObserved, ce::fps_limiter_policy::ResolveEvaluationsPerGameFrame(site, fgActive, fgMultiplier));
        const uint32_t gameSleepCount = sleepProgress.gameSleepCount;
        const uint32_t freshSleepCount = sleepProgress.freshSleepCount;
        const bool recentPresentGap = sleepProgress.recentPresentGap;
        const auto reflexDecision = ce::fps_limiter_policy::ResolveReflexPacingDecision(
            explicitReflexMode, gameActivated, gameSleepObserved, gameSleepRecent, sleepProgress.coversEvaluation,
            freshSleepCount, recentPresentGap);
        const bool reflexHandoffReady = reflexDecision.useGameSleepHandoff;
        const bool reflexPushOk = g_ReflexLimiter.PushFpsLimit();
        const bool reflexDeviceReady = g_ReflexLimiter.HasDevice();

        if (reflexHandoffReady) {
            reflexLimiterActive_ = true;
            loggedNativeFallback_ = false;
            g_ReflexLimiter.ConfigureHybridPacing(qpcFrequency, cadencePlan.renderCadenceTargetFps,
                                                  cadencePlan.renderCadenceScale);

            if (!reflexNativeSleepActive_) {
                reflexNativeSleepActive_ = true;
                TraceLog("Apply: REFLEX native resume");
                HookLog("FPS Limiter: Reflex Sleep resumed; returning to native pacing");
            }
            NoteReflexDriverHandoff(sleepProgress, site);

            if (!reflexLoggedSuccess_) {
                TraceLog("Apply: REFLEX hybrid target=%d gameSleep=%d gameActive=%d fresh=%u", effectiveTargetFps,
                         gameSleepObserved ? 1 : 0, gameActivated ? 1 : 0, freshSleepCount);
                HookLog(
                    "FPS Limiter: Reflex hybrid active (target=%d fps, native low-latency + local pacing, "
                    "gameSleep=%d, gameActive=%d, freshSleep=%u)",
                    effectiveTargetFps, gameSleepObserved ? 1 : 0, gameActivated ? 1 : 0, freshSleepCount);
                reflexLoggedSuccess_ = true;
            }

            isActivelyLimiting_.store(false, std::memory_order_relaxed);
            lastActualWaitUs_ = 0;
            LARGE_INTEGER retQpc;
            retQpc.QuadPart = ReadClock();
            lastApplyReturnQpc = retQpc.QuadPart;
            return;
        } else if (TryHandleReflexNativeWarmup(reflexDecision.useGameSleepWarmup, reflexPushOk, sleepProgress)) {
            return;
        } else {
            g_ReflexLimiter.DisableHybridPacing();
            const bool ceOwnedSleepCandidate = reflexDecision.useExplicitLocalCadence;
            bool ceOwnedSleepOk = false;
            int64_t ceOwnedSleepUs = 0;
            if (ceOwnedSleepCandidate) {
                EnsureTimerResolution();
                isActivelyLimiting_.store(true, std::memory_order_relaxed);
                if (!interposerOutput && ce::fps_limiter_policy::ShouldRunExplicitReflexCadencePostPresent(
                        reflexDecision, allowPostPresentReflexCadence)) {
                    reflexPostPresentCadencePending_ = true;
                    reflexPostPresentTargetFps_ = presentTargetFps;
                    reflexPostPresentCaptureSync_ = usingCaptureSync;
                    reflexPostPresentPushOk_ = reflexPushOk;
                    reflexPostPresentDeviceReady_ = reflexDeviceReady;
                    reflexPostPresentRecentGap_ = recentPresentGap;
                    reflexPostPresentSkipSleep_ = reflexPushOk;
                    reflexLimiterActive_ = true;
                    reflexNativeSleepActive_ = false;
                    loggedNativeFallback_ = false;
                    lastActualWaitUs_ = 0;
                    if (!reflexPostPresentArmedLogged_) {
                        TraceLog(
                            "Apply: REFLEX post-present armed target=%d push=%d device=%d gap=%d "
                            "skipSleep=%d",
                            effectiveTargetFps, reflexPushOk ? 1 : 0, reflexDeviceReady ? 1 : 0,
                            recentPresentGap ? 1 : 0, reflexPostPresentSkipSleep_ ? 1 : 0);
                        HookLog(
                            "FPS Limiter: Reflex explicit mode armed for post-present pacing "
                            "(target=%d fps, push=%d, device=%d, skipSleep=%d)",
                            effectiveTargetFps, reflexPushOk ? 1 : 0, reflexDeviceReady ? 1 : 0,
                            reflexPostPresentSkipSleep_ ? 1 : 0);
                        reflexPostPresentArmedLogged_ = true;
                    }
                    lastApplyReturnQpc = ReadClock();
                    return;
                }
                const auto cadence = RunLocalCadence(cadenceTargetFps, cadenceScale, usingCaptureSync);
                if (interposerOutput) {
                    // Reflex's base-frame sleep belongs to the game, while
                    // this worker needs all the output slots of its group.
                    NoteInterposerGroupCadence(cadence, fgMultiplier);
                    lastActualWaitUs_ = cadence.actualWaitUs;
                    return;
                }

                LARGE_INTEGER sleepStart;
                LARGE_INTEGER sleepEnd;
                sleepStart.QuadPart = ReadClock();
                ceOwnedSleepOk = g_ReflexLimiter.Sleep();
                sleepEnd.QuadPart = ReadClock();
                ceOwnedSleepUs = ((sleepEnd.QuadPart - sleepStart.QuadPart) * 1000000) / qpcFrequency;

                reflexLimiterActive_ = true;
                reflexNativeSleepActive_ = false;
                loggedNativeFallback_ = false;
                lastActualWaitUs_ = cadence.actualWaitUs + ceOwnedSleepUs;
                if (!reflexLoggedSuccess_) {
                    TraceLog(
                        "Apply: REFLEX local cadence target=%d waitUs=%lld sleepUs=%lld sleepOk=%d push=%d "
                        "device=%d gap=%d",
                        effectiveTargetFps, cadence.actualWaitUs, ceOwnedSleepUs, ceOwnedSleepOk ? 1 : 0,
                        reflexPushOk ? 1 : 0, reflexDeviceReady ? 1 : 0, recentPresentGap ? 1 : 0);
                    HookLog(
                        "FPS Limiter: Reflex explicit mode active (target=%d fps, local low-latency cadence + "
                        "CE-owned NvAPI Sleep, wait=%lldus, sleep=%lldus, sleepOk=%d, device=%d)",
                        effectiveTargetFps, cadence.actualWaitUs, ceOwnedSleepUs, ceOwnedSleepOk ? 1 : 0,
                        reflexDeviceReady ? 1 : 0);
                    reflexLoggedSuccess_ = true;
                }
                if (cadence.emitStats) {
                    TraceLog("Apply: REFLEX local stats frames=%u waitUs=%lld avgFps=%.1f instFps=%.1f target=%d",
                             cadence.frameCount, cadence.scheduledWaitUs, cadence.avgFps, cadence.instantFps,
                             effectiveTargetFps);
                    HookLog(
                        "FPS Limiter: Reflex local cadence (%u frames): lastWait=%lldus avgFps=%.1f "
                        "instFps=%.1f target=%d sleepOk=%d",
                        cadence.frameCount, cadence.scheduledWaitUs, cadence.avgFps, cadence.instantFps,
                        effectiveTargetFps, ceOwnedSleepOk ? 1 : 0);
                }
                lastApplyReturnQpc = ReadClock();
                return;
            }

            PauseReflexNativeSleep(sleepProgress, reflexSleepGraceMs, gameSleepRecent);
            reflexNativeSleepActive_ = false;
            reflexLimiterActive_ = false;
            if (!loggedNativeFallback_) {
                TraceLog(
                    "Apply: REFLEX timer fallback gameActive=%d gameSleep=%d push=%d sleepCount=%u fresh=%u "
                    "recent=%d gap=%d device=%d inlineHooks=%d",
                    gameActivated ? 1 : 0, gameSleepObserved ? 1 : 0, reflexPushOk ? 1 : 0, gameSleepCount,
                    freshSleepCount, gameSleepRecent ? 1 : 0, recentPresentGap ? 1 : 0, reflexDeviceReady ? 1 : 0,
                    g_ReflexLimiter.AreInlineHooksInstalled() ? 1 : 0);
                if (recentPresentGap) {
                    HookLog(
                        "FPS Limiter: Recent Present gap detected during Reflex activation; holding timer fallback "
                        "until pacing restabilizes");
                } else if (gameSleepObserved && freshSleepCount < 3) {
                    HookLog(
                        "FPS Limiter: Reflex Sleep observed but waiting for a fresh stable Sleep streak; using "
                        "timer fallback");
                } else if (reflexPushOk) {
                    HookLog(
                        "FPS Limiter: Reflex armed but native Sleep cadence is not stable yet; using timer "
                        "fallback (gameSleep=%d sleepRecent=%d sleepCount=%u fresh=%u inlineHooks=%d)",
                        gameSleepObserved ? 1 : 0, gameSleepRecent ? 1 : 0, gameSleepCount, freshSleepCount,
                        g_ReflexLimiter.AreInlineHooksInstalled() ? 1 : 0);
                } else {
                    HookLog("FPS Limiter: Reflex native mode unavailable at runtime; using timer fallback");
                }
                loggedNativeFallback_ = true;
            } else {
                static uint32_t s_fallbackDiagCounter = 0;
                s_fallbackDiagCounter++;
                if (s_fallbackDiagCounter % 600 == 0) {
                    HookLog(
                        "FPS Limiter: Reflex timer fallback diagnostic (frame %u): gameActive=%d sleepObserved=%d "
                        "sleepRecent=%d sleepCount=%u fresh=%u push=%d gap=%d inlineHooks=%d",
                        s_fallbackDiagCounter, gameActivated ? 1 : 0, gameSleepObserved ? 1 : 0,
                        gameSleepRecent ? 1 : 0, gameSleepCount, freshSleepCount, reflexPushOk ? 1 : 0,
                        recentPresentGap ? 1 : 0, g_ReflexLimiter.AreInlineHooksInstalled() ? 1 : 0);
                }
            }
        }
    } else if (reflexLimiterActive_ || reflexNativeSleepActive_ || g_ReflexLimiter.GetTargetIntervalUs() != 0) {
        // Clear any stale Reflex override even if native pacing never fully
        // handed off. Otherwise later game-managed Reflex calls can inherit
        // our old interval after FG turns off.
        ResetReflexNativePacingState();
    } else if (!explicitReflexMode) {
        g_ReflexLimiter.SetManualLimiterConfiguredOrActive(false);
    }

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
