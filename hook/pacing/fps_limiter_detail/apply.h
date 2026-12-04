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
    // The values the mode, Reflex and timer phases below still read, under the
    // names they read them; fps_limiter_detail/apply_phases.h carries the data.
    LARGE_INTEGER nowQpc;
    nowQpc.QuadPart = frame.nowQpc;
    const bool interposerOutput = frame.interposerOutput;
    const bool captureRequested = frame.captureRequested;
    const bool externalNativeCallbacks = frame.externalNativeCallbacks;
    const ce::fg_runtime::RuntimeMode fgRuntimeMode = frame.fgRuntimeMode;
    const bool fgRuntimeSignaledActive = frame.fgRuntimeSignaledActive;
    const int fgRuntimeSignaledMultiplier = frame.fgRuntimeSignaledMultiplier;
    const bool externalNativeGameActive = frame.externalNativeGameActive;
    const bool dlssgGenerationIdle = frame.dlssgGenerationIdle;
    const bool fgActive = frame.fgActive;
    const int fgMultiplier = frame.fgMultiplier;
    const char* fgPacingProof = frame.fgPacingProof;
    const int targetFps = frame.targetFps;
    const bool usingCaptureSync = frame.usingCaptureSync;
    const uint32_t configuredMode = frame.configuredMode;
    const char* constraintName = frame.constraintName;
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
    const int nativeDriverTargetFps = plan.nativeDriverTargetFps;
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
    if (ApplyDuplicatePresentSkip(frame, plan, useDuplicateWindow) ==
        ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished) {
        return;
    }
    RecheckNativePacingApis();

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
                                      (static_cast<uint32_t>(frame.usesDisplayVblankCeiling ? 1 : 0) << 9);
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
    g_ReflexLimiter.SetManualLimiterConfiguredOrActive(frame.limiterActive && explicitReflexMode);

    // Log mode transitions - always log on first activation to confirm mode
    if (!loggedActive_ || lastTargetFps_ != effectiveTargetFps || lastUsedCaptureSync_ != usingCaptureSync ||
        lastEffectiveMode_ != effectiveMode || lastFGActive_ != fgActive || lastFGMultiplier_ != fgMultiplier ||
        lastFGRuntimeSignaledActive_ != fgRuntimeSignaledActive ||
        lastFGRuntimeSignaledMultiplier_ != fgRuntimeSignaledMultiplier ||
        lastCadenceTargetFps_ != cadenceTargetFps || lastCadenceScale_ != cadenceScale ||
        lastNativeDriverTargetFps_ != nativeDriverTargetFps ||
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
                  frame.captureOutputEquivalentFps, frame.generalTargetFps,
                  frame.captureSourceIsFinalOutput ? "final" : "base", static_cast<unsigned>(site));
        HookLog(
            "FPS Limiter: Active (sync=%s, limiter=%s, target=%d, effective=%d, group=%d/%d, fg=%d/%dx, "
            "fgSignal=%d/%dx, fgProof=%s, driver=%d, capReq=%d, constraints=capture:%d/output general:%d "
            "vblankCeiling:%d, captureSource=%s, site=%u)%s",
            constraintName, modeStr, targetFps, effectiveTargetFps, cadenceTargetFps,
            cadenceScale, fgActive ? 1 : 0, fgMultiplier, fgRuntimeSignaledActive ? 1 : 0,
            fgRuntimeSignaledMultiplier, fgPacingProof, nativeDriverTargetFps, captureRequested ? 1 : 0,
            frame.captureOutputEquivalentFps, frame.generalTargetFps,
            frame.displayCeilingTargetFps,
            frame.captureSourceIsFinalOutput ? "final" : "base", static_cast<unsigned>(site), availNote);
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
        lastCaptureOutputEquivalentFps_ = frame.captureOutputEquivalentFps;
        lastGeneralConstraintFps_ = frame.generalTargetFps;
        lastCaptureSourceFinalOutput_ = frame.captureSourceIsFinalOutput;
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
