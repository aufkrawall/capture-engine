#pragma once

// Out-of-line FpsLimiter member definitions for Apply()'s admission and gate
// half: the cadence plan, the output-group epoch and classification, the
// cadence-lock gate, the inactive duplicate window and the native-API recheck.
// Included by fps_limiter.h after the class body; kept inline so the hot path
// is unchanged. The phases are ordered in fps_limiter_detail/apply.h and the
// values they hand over are fps_limiter_detail/apply_phases.h.

#include "hook/pacing/fps_limiter.h"

// The cadence plan one Apply() call paces on, plus the render grid the Reflex
// hand-off needs. `plan` carries the resolved targets only; the policy objects
// that produced them never leave this function.
inline ce::fps_limiter_detail::ApplyPacingPlan FpsLimiter::ResolveApplyPacingPlan(
    const ce::fps_limiter_detail::ApplyFrame& frame) {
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
    ce::fps_limiter_detail::ApplyPacingPlan plan;
    const bool scaleForFrameGeneration = ce::fps_limiter_policy::ShouldScaleTargetForFrameGeneration(
        frame.usingCaptureSync, frame.injectVideoCaptureRequested, frame.injectFinalOutputAvailable);
    plan.effectiveTargetFps = ce::fps_limiter_policy::ResolveFrameGenerationBaseTarget(
        frame.targetFps, frame.fgActive, frame.fgMultiplier, scaleForFrameGeneration);
    const auto cadencePlan = ce::fps_limiter_policy::ResolveLocalCadencePlan(
        frame.targetFps, plan.effectiveTargetFps, frame.fgActive, frame.fgMultiplier, scaleForFrameGeneration,
        frame.site);
    plan.cadenceScale = cadencePlan.presentCadenceScale;
    plan.cadenceTargetFps = cadencePlan.presentCadenceTargetFps;
    plan.presentTargetFps = cadencePlan.presentTargetFps;
    // A driver-owned low-latency interval that already accounts for NVIDIA's
    // generated frames takes the OUTPUT rate, never the FG-divided base target
    // CE's own cadence paces on - see ResolveNativeDriverPacingTargetFps().
    plan.nativeDriverTargetFps = ce::fps_limiter_policy::ResolveNativeDriverPacingTargetFps(
        frame.targetFps, plan.effectiveTargetFps, frame.fgActive, frame.fgMultiplier, scaleForFrameGeneration,
        ce::fps_limiter_policy::DriverLowLatencyIntervalCoversGeneratedFrames(frame.fgRuntimeMode));
    plan.renderCadenceTargetFps = cadencePlan.renderCadenceTargetFps;
    plan.renderCadenceScale = cadencePlan.renderCadenceScale;
    return plan;
}

// Classifies this callback into the output group its configuration implies.
// `interposerOutputIndex` is the interposer ordinal this callback opened, left
// at 0 for every other site; the caller takes the interposer step on it.
inline ce::fps_limiter_detail::ApplyPhaseOutcome FpsLimiter::AdmitApplyOutputGroup(
    const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
    uint32_t& interposerOutputIndex) {
    // Admission epoch: any change of the configuration that shapes the output
    // groups (limiter activity, capture source, FG state, multiplier, cadence
    // grid) re-bases the ordinal BEFORE the next classification. That way the
    // first callback of a new configuration owns a clean cadence slot, and a
    // reset can never discard the group the current callback just opened.
    const uint32_t admissionKey = (frame.limiterActive ? 1u : 0u) | (frame.usingCaptureSync ? 2u : 0u) |
                                  (frame.fgActive ? 4u : 0u) | (frame.finalOutputBoundary ? 8u : 0u) |
                                  (static_cast<uint32_t>(frame.fgMultiplier & 0x7) << 4) |
                                  (static_cast<uint32_t>(std::clamp(plan.cadenceTargetFps, 0, 0xFFFF)) << 7) |
                                  (static_cast<uint32_t>(std::clamp(plan.cadenceScale, 0, 0x7)) << 23);
    {
        std::lock_guard<std::mutex> admissionLock(admissionMutex_);
        if (admissionKey != lastAdmissionKey_) {
            lastAdmissionKey_ = admissionKey;
            if (groupAdmission_.Reset()) {
                groupAdmissionResetCount_.fetch_add(1, std::memory_order_relaxed);
            }
            interposerGroups_.Reset();
        }
        if (frame.interposerOutput) {
            boundaryCallbackCount_.fetch_add(1, std::memory_order_relaxed);
            interposerOutputIndex = interposerGroups_.Next(
                GetCurrentThreadId(),
                ce::fps_limiter_policy::ResolveOutputGroupAdmissionMultiplier(frame.fgActive, frame.fgMultiplier));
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
        if (frame.finalOutputBoundary) {
            boundaryCallbackCount_.fetch_add(1, std::memory_order_relaxed);
            if (groupAdmission_.Classify(ce::fps_limiter_policy::ResolveOutputGroupAdmissionMultiplier(
                    frame.fgActive, frame.fgMultiplier)) ==
                ce::fps_limiter_policy::OutputGroupAdmission::Decision::kPassGeneratedSlot) {
                generatedSlotPassCount_.fetch_add(1, std::memory_order_relaxed);
                lastActualWaitUs_ = 0;
                return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
            }
            pacedGroupCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return ce::fps_limiter_detail::ApplyPhaseOutcome::kContinue;
}

// Discards the pending output-group ordinal the classification above handed
// out, outside Apply(); the class body documents when the boundary moves.
inline void FpsLimiter::ResetOutputGroupAdmission() {
    std::lock_guard<std::mutex> admissionLock(admissionMutex_);
    if (groupAdmission_.Reset()) {
        groupAdmissionResetCount_.fetch_add(1, std::memory_order_relaxed);
    }
    interposerGroups_.Reset();
}

// Takes the cadence lock the way this site's contract requires - blocking when
// the grid has to serialize every entry, non-blocking otherwise - and reports
// whether this callback owns a cadence slot at all. False is the non-strict
// try_lock failure, which is a return from Apply(); on true `lock` is held and
// stays held for the rest of Apply().
inline bool FpsLimiter::AcquireApplyCadenceGate(const ce::fps_limiter_detail::ApplyFrame& frame,
                                                std::unique_lock<std::mutex>& lock, bool& strictGrid,
                                                bool& useDuplicateWindow) {
    // Strict grid pacing: every paced present must be gated by the cadence
    // grid, even when another present thread is currently inside the cadence.
    // Blocking on the cadence lock serializes concurrent present streams so
    // each group owner gets its own grid slot (one present per target
    // interval), instead of letting the later present skip the wait and reach
    // the swapchain unpaced. The legacy try-lock path keeps its non-blocking
    // behavior for call sites whose second call is a duplicate of the same
    // frame (DXVK Present+PresentEx). A swapchain acquire is never such a
    // call site - one acquire is one frame - so it takes the strict path.
    strictGrid = ce::fps_limiter_policy::ShouldGateEveryApplyOnCadenceGrid(frame.site, frame.fgActive);
    useDuplicateWindow = ce::fps_limiter_policy::ShouldUseDuplicatePresentWindow(frame.site, frame.fgActive);
    if (strictGrid) {
        LARGE_INTEGER lockStart, lockEnd, lockFreq;
        lockStart.QuadPart = ReadClock();
        lock.lock();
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
    } else if (!lock.try_lock()) {
        concurrentApplySkips_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (frame.interposerOutput) {
        interposerSchedule_.Clear(GetCurrentThreadId());  // this group's slots exist only if the timer path below arms them
    }
    return true;
}

// The inactive duplicate window: only a site that can deliver a second entry
// for one frame reaches it, and only while the limiter is not already pacing.
// The comparison uses the single clock read PrepareApplyFrame took.
inline ce::fps_limiter_detail::ApplyPhaseOutcome FpsLimiter::ApplyDuplicatePresentSkip(
    const ce::fps_limiter_detail::ApplyFrame& frame, bool useDuplicateWindow) {
    // Dedup guard: DXVK fires Present+PresentEx per render frame. The second call
    // arrives within ~1ms. Skip if called within 2ms of the previous return.
    // BUT: when the FPS limiter is active and ALLOW_TEARING disables vsync,
    // frames arrive very fast (1-2ms) and dedup would skip legitimate frames.
    // Only apply dedup when the limiter is NOT active. Neither dedup path is
    // reachable from a swapchain acquire: see ShouldUseDuplicatePresentWindow.
    if (!isActivelyLimiting_.load(std::memory_order_relaxed) && useDuplicateWindow) {
        const int64_t kDedupTicks = qpcFrequency / 500;  // 2ms
        if (lastApplyReturnQpc != 0 && (frame.nowQpc - lastApplyReturnQpc) < kDedupTicks) {
            applyDedupCount_++;
            lastActualWaitUs_ = 0;
            return ce::fps_limiter_detail::ApplyPhaseOutcome::kFinished;
        }
    }
    return ce::fps_limiter_detail::ApplyPhaseOutcome::kContinue;
}

// The periodic native-API recheck: games may load Reflex dynamically, so it is
// probed every ~250ms rather than only at startup.
inline void FpsLimiter::RecheckNativePacingApis() {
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
}
