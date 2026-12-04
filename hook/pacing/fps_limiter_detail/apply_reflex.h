#pragma once

// Out-of-line FpsLimiter member definitions for Apply()'s Reflex phase: the lazy
// device supply, the driver target, the game-owned Sleep hand-off and its
// warmup, the CE-owned Sleep, the timer-fallback diagnostics and the resets of a
// stale override. Included by fps_limiter.h after the class body; kept inline so
// the hot path is unchanged. The phases are ordered in
// fps_limiter_detail/apply.h and the values they hand over are
// fps_limiter_detail/apply_phases.h.

#include "hook/pacing/fps_limiter.h"

// Each early return here is the return the inline code made, so kFinished means
// the coordinator returns now and kContinue means this frame reaches the timer
// path below.
inline ce::fps_limiter_detail::ApplyPhaseOutcome FpsLimiter::RunApplyReflexPhase(
    const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
    const ce::fps_limiter_detail::ApplyModePlan& mode) {
    if (mode.effectiveMode == LimiterModeValues::kNative && g_ReflexLimiter.IsAvailable()) {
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
            plan.nativeDriverTargetFps, frame.dlssgGenerationIdle, frame.fgRuntimeSignaledMultiplier,
            ce::fps_limiter_policy::DriverLowLatencyIntervalCoversGeneratedFrames(frame.fgRuntimeMode)));
        const bool gameSleepObserved = g_ReflexLimiter.HasObservedGameSleep();
        uint32_t reflexSleepGraceMs = 50;
        if (plan.effectiveTargetFps > 0) {
            uint32_t frameTimeMs = static_cast<uint32_t>(1000 / plan.effectiveTargetFps);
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
            gameSleepObserved,
            ce::fps_limiter_policy::ResolveEvaluationsPerGameFrame(frame.site, frame.fgActive, frame.fgMultiplier));
        const uint32_t gameSleepCount = sleepProgress.gameSleepCount;
        const uint32_t freshSleepCount = sleepProgress.freshSleepCount;
        const bool recentPresentGap = sleepProgress.recentPresentGap;
        const auto reflexDecision = ce::fps_limiter_policy::ResolveReflexPacingDecision(
            mode.explicitReflexMode, gameActivated, gameSleepObserved, gameSleepRecent, sleepProgress.coversEvaluation,
            freshSleepCount, recentPresentGap);
        const bool reflexHandoffReady = reflexDecision.useGameSleepHandoff;
        const bool reflexPushOk = g_ReflexLimiter.PushFpsLimit();
        const bool reflexDeviceReady = g_ReflexLimiter.HasDevice();

        if (reflexHandoffReady) {
            reflexLimiterActive_ = true;
            loggedNativeFallback_ = false;
            g_ReflexLimiter.ConfigureHybridPacing(qpcFrequency, plan.renderCadenceTargetFps,
                                                  plan.renderCadenceScale);

            if (!reflexNativeSleepActive_) {
                reflexNativeSleepActive_ = true;
                TraceLog("Apply: REFLEX native resume");
                HookLog("FPS Limiter: Reflex Sleep resumed; returning to native pacing");
            }
            NoteReflexDriverHandoff(sleepProgress, frame.site);

            if (!reflexLoggedSuccess_) {
                TraceLog("Apply: REFLEX hybrid target=%d gameSleep=%d gameActive=%d fresh=%u", plan.effectiveTargetFps,
                         gameSleepObserved ? 1 : 0, gameActivated ? 1 : 0, freshSleepCount);
                HookLog(
                    "FPS Limiter: Reflex hybrid active (target=%d fps, native low-latency + local pacing, "
                    "gameSleep=%d, gameActive=%d, freshSleep=%u)",
                    plan.effectiveTargetFps, gameSleepObserved ? 1 : 0, gameActivated ? 1 : 0, freshSleepCount);
                reflexLoggedSuccess_ = true;
            }

            isActivelyLimiting_.store(false, std::memory_order_relaxed);
            lastActualWaitUs_ = 0;
            LARGE_INTEGER retQpc;
            retQpc.QuadPart = ReadClock();
            lastApplyReturnQpc = retQpc.QuadPart;
            return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
        } else if (TryHandleReflexNativeWarmup(reflexDecision.useGameSleepWarmup, reflexPushOk, sleepProgress)) {
            return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
        } else {
            g_ReflexLimiter.DisableHybridPacing();
            const bool ceOwnedSleepCandidate = reflexDecision.useExplicitLocalCadence;
            bool ceOwnedSleepOk = false;
            int64_t ceOwnedSleepUs = 0;
            if (ceOwnedSleepCandidate) {
                EnsureTimerResolution();
                isActivelyLimiting_.store(true, std::memory_order_relaxed);
                if (!frame.interposerOutput && ce::fps_limiter_policy::ShouldRunExplicitReflexCadencePostPresent(
                        reflexDecision, frame.allowPostPresentReflexCadence)) {
                    reflexPostPresentCadencePending_ = true;
                    reflexPostPresentTargetFps_ = plan.presentTargetFps;
                    reflexPostPresentCaptureSync_ = frame.usingCaptureSync;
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
                            plan.effectiveTargetFps, reflexPushOk ? 1 : 0, reflexDeviceReady ? 1 : 0,
                            recentPresentGap ? 1 : 0, reflexPostPresentSkipSleep_ ? 1 : 0);
                        HookLog(
                            "FPS Limiter: Reflex explicit mode armed for post-present pacing "
                            "(target=%d fps, push=%d, device=%d, skipSleep=%d)",
                            plan.effectiveTargetFps, reflexPushOk ? 1 : 0, reflexDeviceReady ? 1 : 0,
                            reflexPostPresentSkipSleep_ ? 1 : 0);
                        reflexPostPresentArmedLogged_ = true;
                    }
                    lastApplyReturnQpc = ReadClock();
                    return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
                }
                const auto cadence = RunLocalCadence(plan.cadenceTargetFps, plan.cadenceScale, frame.usingCaptureSync);
                if (frame.interposerOutput) {
                    // Reflex's base-frame sleep belongs to the game, while
                    // this worker needs all the output slots of its group.
                    NoteInterposerGroupCadence(cadence, frame.fgMultiplier);
                    lastActualWaitUs_ = cadence.actualWaitUs;
                    return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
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
                        plan.effectiveTargetFps, cadence.actualWaitUs, ceOwnedSleepUs, ceOwnedSleepOk ? 1 : 0,
                        reflexPushOk ? 1 : 0, reflexDeviceReady ? 1 : 0, recentPresentGap ? 1 : 0);
                    HookLog(
                        "FPS Limiter: Reflex explicit mode active (target=%d fps, local low-latency cadence + "
                        "CE-owned NvAPI Sleep, wait=%lldus, sleep=%lldus, sleepOk=%d, device=%d)",
                        plan.effectiveTargetFps, cadence.actualWaitUs, ceOwnedSleepUs, ceOwnedSleepOk ? 1 : 0,
                        reflexDeviceReady ? 1 : 0);
                    reflexLoggedSuccess_ = true;
                }
                if (cadence.emitStats) {
                    TraceLog("Apply: REFLEX local stats frames=%u waitUs=%lld avgFps=%.1f instFps=%.1f target=%d",
                             cadence.frameCount, cadence.scheduledWaitUs, cadence.avgFps, cadence.instantFps,
                             plan.effectiveTargetFps);
                    HookLog(
                        "FPS Limiter: Reflex local cadence (%u frames): lastWait=%lldus avgFps=%.1f "
                        "instFps=%.1f target=%d sleepOk=%d",
                        cadence.frameCount, cadence.scheduledWaitUs, cadence.avgFps, cadence.instantFps,
                        plan.effectiveTargetFps, ceOwnedSleepOk ? 1 : 0);
                }
                lastApplyReturnQpc = ReadClock();
                return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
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
    } else if (!mode.explicitReflexMode) {
        g_ReflexLimiter.SetManualLimiterConfiguredOrActive(false);
    }
    return ce::fps_limiter_detail::ApplyPhaseOutcome::kContinue;
}
