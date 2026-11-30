#pragma once

// Out-of-line ReflexLimiter member definitions. Included by reflex_limiter.h
// after the class body; kept inline so the hot path is unchanged.

#include "hook/pacing/reflex_limiter.h"
#include "hook/pacing/reflex_limiter_detail/translation_wrapper.h"
#include "hook/runtime/hook_clock.h"

inline void ReflexLimiter::ProbeDeviceImplementation(IUnknown* device) {
    if (!device) {
        return;
    }
    // Probe once per device, not once per hand-over: the probe costs module and path syscalls, and
    // a suppressed limiter holds no device, so keying the guard on lastDevice_ would re-probe every
    // frame on exactly the wrapper path it protects.
    if (IsRecentlyProbedDevice(device)) {
        return;
    }
    // Only an answer is remembered. A probe that decided nothing - an unreadable object, a module
    // already unloaded, a GetModuleFileNameA path at or over MAX_PATH - is not evidence, so it is
    // asked again on the next hand-over instead of being cached as a verdict: cached, it would never
    // be asked again, and Init()'s deferred-resolution budget would conclude "native" on no evidence.
    if (!NoteDeviceImplementation(device)) {
        return;
    }
    RememberProbedDevice(device);
}

inline bool ReflexLimiter::IsRecentlyProbedDevice(IUnknown* device) const {
    for (size_t slot = 0; slot < kProbedDeviceCapacity; ++slot) {
        if (probedDevices_[slot].load(std::memory_order_acquire) == device) {
            return true;
        }
    }
    return false;
}

inline void ReflexLimiter::RememberProbedDevice(IUnknown* device) {
    const size_t slot = probedDeviceCursor_.fetch_add(1, std::memory_order_relaxed) % kProbedDeviceCapacity;
    probedDevices_[slot].store(device, std::memory_order_release);
}

// The layer reads the engine name once per instance, so a repeated name costs nothing: a latched
// fact answers every later call and neither direction can undo the other.
inline void ReflexLimiter::NoteVulkanInstanceEngineName(const char* engineName) {
    if (!engineName || !engineName[0]) {
        // An instance that names no engine is not an answer. A translation layer that names nothing
        // must not be mistaken for a native application, and guessing the other way would suppress
        // a native path on no evidence, so the fact stays unknown.
        return;
    }
    if (ce::reflex_translation_wrapper::IsD3DToVulkanTranslationEngine(engineName)) {
        SuppressForTranslationWrapper(engineName);
        return;
    }
    // A name nothing recognises is not proof that this process's Direct3D implementation is
    // Microsoft's: a Direct3D game on DXVK can create a Vulkan instance of its own before DXVK
    // creates the one that names itself. The permitting answer is the expensive direction - it
    // installs the nvapi_QueryInterface patch, and an IAT patch cannot be taken back - so a
    // replacement d3d11.dll that is already resident withholds it. The pull that runs later, when
    // such a DLL has loaded, is where the answer is meant to come from.
    if (ce::reflex_translation_wrapper::MapsReplacementD3D11Implementation()) {
        return;
    }
    // Any other name is a Vulkan-native application: nothing replaced this process's D3D11
    // implementation, so the fact can be answered without a device. This is the only hand-over a
    // process without a Direct3D present path ever makes, and serving it is what keeps the
    // deferral from holding back the nvapi_QueryInterface interception a DLSS override consumer
    // asked for.
    NoteNativeImplementation(engineName);
}

inline bool ReflexLimiter::NoteDeviceImplementation(IUnknown* device) {
    char implementationPath[MAX_PATH] = {};
    if (!ce::reflex_translation_wrapper::TryGetImplementationModulePath(device, implementationPath,
                                                                        sizeof(implementationPath))) {
        // No answer: leave the fact as it is and let the next hand-over ask again.
        return false;
    }
    return NoteD3D11ImplementationPath(implementationPath,
                                       ce::reflex_translation_wrapper::ProcessPresentsThroughVulkan());
}

inline bool ReflexLimiter::NoteD3D11ImplementationPath(const char* implementationPath,
                                                       bool presentsThroughVulkan) {
    switch (ce::reflex_translation_wrapper::DecideDeviceImplementation(implementationPath,
                                                                      presentsThroughVulkan)) {
        case ce::reflex_translation_wrapper::ImplementationDecision::kReplacementD3D11:
            // Only a d3d11.dll from outside the system directory lands here. A native D3D12
            // device is implemented by the system's d3d12.dll or D3D12Core.dll, and a
            // ReShade-style proxy keeps its vtable entries in its own module, so neither can
            // suppress this limiter - whatever wrapper DLLs the process maps.
            SuppressForTranslationWrapper(implementationPath);
            return true;
        case ce::reflex_translation_wrapper::ImplementationDecision::kNative:
            NoteNativeImplementation(implementationPath);
            return true;
        case ce::reflex_translation_wrapper::ImplementationDecision::kUnresolved:
            break;
    }
    return false;
}

inline void ReflexLimiter::NoteNativeImplementation(const char* evidence) {
    const uint8_t wrapperFact = static_cast<uint8_t>(Implementation::kTranslationWrapper);
    if (implementationFact_.load(std::memory_order_acquire) == wrapperFact) {
        // Sticky: a replacement device in this process already forbade pacing, and the work it
        // forbade cannot be taken back (see SuppressForTranslationWrapper). A later native
        // device must not relax the fact, so it is never written here.
        return;
    }
    const auto previous = static_cast<Implementation>(implementationFact_.exchange(
        static_cast<uint8_t>(Implementation::kNative), std::memory_order_acq_rel));
    if (previous == Implementation::kTranslationWrapper) {
        // Lost the race to a replacement fact between the load above and the exchange: put the
        // latch back so a concurrent suppression still wins.
        implementationFact_.store(wrapperFact, std::memory_order_release);
        return;
    }
    if (previous == Implementation::kUnknown) {
        HookLogImportant("ReflexLimiter: Implementation is native, native pacing available (%s)",
                         evidence && evidence[0] ? evidence : "unknown module");
    }

    // Serve the work a deferred Init() and a pre-fact request left waiting, in the order the
    // driver pointers have to exist: resolve, then the interception, then the game-owned arms.
    if (reflexResolutionDeferred_.exchange(false, std::memory_order_acq_rel)) {
        Init();
    }
    InstallQueryInterfaceInterceptionIfWanted();
    EnsureGameOwnedReflexHooks();
}

inline void ReflexLimiter::InstallQueryInterfaceInterceptionIfWanted() {
    if (GetImplementation() != Implementation::kNative) {
        return;
    }
    if (!queryInterfaceInterceptionRequested_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
#if REFLEX_IAT_HOOK_AVAILABLE
    RegisterQueryInterfaceHook();
#endif
}

inline void ReflexLimiter::SuppressForTranslationWrapper(const char* wrapperName) {
    const auto previous = static_cast<Implementation>(implementationFact_.exchange(
        static_cast<uint8_t>(Implementation::kTranslationWrapper), std::memory_order_acq_rel));
    if (previous == Implementation::kTranslationWrapper) {
        return;
    }
    // A wrapper forbids everything that could still be installed: a request made before the
    // fact was known dies here instead of being served later.
    queryInterfaceInterceptionRequested_.store(false, std::memory_order_release);
    reflexResolutionDeferred_.store(false, std::memory_order_release);

    // Nothing this limiter armed may outlive the gate: no target, no device, no
    // pushed interval, no pending rearm, no hybrid spin. Whatever the game itself
    // configured stays with the game. Availability drops too, so the FPS limiter
    // stops selecting native pacing and falls back to its own timer.
    available_.store(false, std::memory_order_release);
    targetIntervalUs_.store(0, std::memory_order_release);
    pushSucceeded_.store(false, std::memory_order_release);
    sleepSucceeded_.store(false, std::memory_order_release);
    manualLimiterConfiguredOrActive_.store(false, std::memory_order_release);
    manualRearmBeforeNextPush_.store(false, std::memory_order_release);
    lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    hasLastSleepModeParams_.store(false, std::memory_order_release);
    lastDevice_ = nullptr;
    DisableHybridPacing();

    HookLogImportant(
        "ReflexLimiter: Suppressed for %s: this present path's implementation is not NVIDIA's, so no nvapi64 "
        "resolve, no nvapi_QueryInterface hook, no FPS-limit push and no NvAPI sleep in this DLL",
        wrapperName && wrapperName[0] ? wrapperName : "an unknown implementation");
}

inline void ReflexLimiter::SetTargetFps(int fps) {
    if (IsTranslationWrapperSuppressed()) {
        return;
    }
    const uint32_t oldInterval = targetIntervalUs_.load(std::memory_order_acquire);
    uint32_t newInterval = 0;
    if (fps <= 0) {
        newInterval = 0;
    } else {
        newInterval = 1000000 / fps;
    }

    if (oldInterval == newInterval) {
        return;
    }

    targetIntervalUs_.store(newInterval, std::memory_order_release);
    lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    ceOwnedSleepLogged_.store(false, std::memory_order_release);
    manualRearmBeforeNextPush_.store(newInterval != 0, std::memory_order_release);

    if (newInterval == 0) {
        if (oldInterval != 0) {
            ClearFpsLimit();
        }
        return;
    }

    HookLogImportant("ReflexLimiter: Target FPS set to %d (intervalUs=%u, inlineHooks=%d)", fps, newInterval,
                     AreInlineHooksInstalled() ? 1 : 0);
    EnsureGameOwnedReflexHooks();
}

inline void ReflexLimiter::ConfigureHybridPacing(int64_t qpcFreq, int fps, int cadenceScale) {
    if (qpcFreq <= 0 || fps <= 0 || cadenceScale <= 0) {
        hybridIntervalTicks_.store(0, std::memory_order_release);
        hybridTargetTick_.store(0, std::memory_order_release);
        return;
    }

    // The hybrid spin runs once per RENDERED frame, so with frame generation
    // its period is the scaled output-group period (freq * multiplier / cap).
    // Deriving it from the floored base target instead capped a 130 fps / 3x
    // configuration at 129.
    const int64_t newIntervalTicks =
        (qpcFreq > INT64_MAX / cadenceScale) ? (qpcFreq / fps) : (qpcFreq * cadenceScale / fps);
    const int64_t oldIntervalTicks = hybridIntervalTicks_.load(std::memory_order_acquire);
    hybridQpcFrequency_.store(qpcFreq, std::memory_order_release);
    hybridIntervalTicks_.store(newIntervalTicks, std::memory_order_release);
    if (newIntervalTicks != oldIntervalTicks) {
        hybridTargetTick_.store(0, std::memory_order_release);
    }
}

inline void ReflexLimiter::ApplyHybridPacingBeforeNativeSleep() {
    const int64_t intervalTicks = hybridIntervalTicks_.load(std::memory_order_acquire);
    const int64_t qpcFrequency = hybridQpcFrequency_.load(std::memory_order_acquire);
    if (intervalTicks <= 0 || qpcFrequency <= 0) {
        return;
    }

    LARGE_INTEGER now;
    ce::hook_clock::QueryCounter(&now);

    int64_t targetTick = hybridTargetTick_.load(std::memory_order_acquire);
    if (targetTick == 0) {
        targetTick = now.QuadPart + intervalTicks / 2;
    }

    while (targetTick > now.QuadPart) {
        const int64_t diffTicks = targetTick - now.QuadPart;
        const int64_t diffUs = (diffTicks * 1000000) / qpcFrequency;
        if (diffUs > 2000) {
            ::Sleep(0);
        } else if (diffUs > 500) {
            SwitchToThread();
        } else {
            _mm_pause();
        }
        ce::hook_clock::QueryCounter(&now);
    }

    hybridTargetTick_.store(targetTick + intervalTicks, std::memory_order_release);
}

inline bool ReflexLimiter::ClearFpsLimit() {
    if (IsTranslationWrapperSuppressed()) {
        return false;
    }
    auto forwardSetSleepMode = GetForwardSetSleepMode();
    if (!forwardSetSleepMode || !lastDevice_) {
        if (pushSucceeded_.exchange(false, std::memory_order_acq_rel)) {
            HookLogImportant("ReflexLimiter: Could not clear FPS limit (SetSleepMode=%p, device=%p)",
                             (void*)forwardSetSleepMode, lastDevice_);
        }
        lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
        return false;
    }

    NV_SET_SLEEP_MODE_PARAMS params = BuildSleepModeParams(0, false);
    NvAPI_Status status = forwardSetSleepMode(lastDevice_, &params);
    if (status == NVAPI_OK) {
        if (pushSucceeded_.exchange(false, std::memory_order_acq_rel)) {
            HookLogImportant("ReflexLimiter: Cleared FPS limit (boost=%u markers=%u lowLatency=%u)",
                             params.bLowLatencyBoost, params.bUseMarkersToOptimize, params.bLowLatencyMode);
        }
        lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
        return true;
    }

    HookLogImportant("ReflexLimiter: Clear FPS limit failed (status=%d boost=%u markers=%u lowLatency=%u)", status,
                     params.bLowLatencyBoost, params.bUseMarkersToOptimize, params.bLowLatencyMode);
    pushSucceeded_.store(false, std::memory_order_release);
    lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    return false;
}

inline bool ReflexLimiter::PushFpsLimit() {
    if (IsTranslationWrapperSuppressed()) {
        pushSucceeded_.store(false, std::memory_order_release);
        return false;
    }
    auto forwardSetSleepMode = GetForwardSetSleepMode();
    if (!forwardSetSleepMode || !lastDevice_) {
        if (!loggedMissingDevice_) {
            HookLogImportant(
                "ReflexLimiter: PushFpsLimit skipped (SetSleepMode=%p, device=%p, intervalUs=%u, available=%d)",
                (void*)forwardSetSleepMode, lastDevice_, targetIntervalUs_.load(std::memory_order_acquire),
                available_.load(std::memory_order_acquire) ? 1 : 0);
            loggedMissingDevice_ = true;
        }
        pushSucceeded_.store(false, std::memory_order_release);
        return false;
    }

    loggedMissingDevice_ = false;

    uint32_t intervalUs = targetIntervalUs_.load(std::memory_order_acquire);
    if (intervalUs == 0) {
        ClearFpsLimit();
        return false;
    }

    if (manualLimiterConfiguredOrActive_.load(std::memory_order_acquire) &&
        manualRearmBeforeNextPush_.exchange(false, std::memory_order_acq_rel)) {
        ForceLowLatencyResetBeforeManualPush(forwardSetSleepMode, intervalUs);
        pushSucceeded_.store(false, std::memory_order_release);
        lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    }

    if (pushSucceeded_.load(std::memory_order_acquire) &&
        lastPushedIntervalUs_.load(std::memory_order_acquire) == intervalUs) {
        return true;
    }

    NV_SET_SLEEP_MODE_PARAMS params = BuildSleepModeParams(intervalUs, true);

    NvAPI_Status status = forwardSetSleepMode(lastDevice_, &params);
    if (status == NVAPI_OK) {
        if (!pushSucceeded_.load(std::memory_order_acquire)) {
            HookLogImportant(
                "ReflexLimiter: Pushed FPS limit (device=%p intervalUs=%u boost=%u markers=%u lowLatency=%u "
                "version=0x%08X)",
                lastDevice_, intervalUs, params.bLowLatencyBoost, params.bUseMarkersToOptimize,
                params.bLowLatencyMode, params.version);
        }
        lastPushedIntervalUs_.store(intervalUs, std::memory_order_release);
        pushSucceeded_.store(true, std::memory_order_release);
        return true;
    }
    static std::atomic<int> s_pushFailLogCount{0};
    const int failCount = s_pushFailLogCount.fetch_add(1, std::memory_order_relaxed);
    if (failCount < 5 || (failCount % 300) == 0) {
        HookLogImportant(
            "ReflexLimiter: PushFpsLimit failed (status=%d device=%p version=0x%08X intervalUs=%u boost=%u "
            "markers=%u lowLatency=%u inlineHooks=%d gameActive=%d)",
            status, lastDevice_, params.version, intervalUs, params.bLowLatencyBoost, params.bUseMarkersToOptimize,
            params.bLowLatencyMode, AreInlineHooksInstalled() ? 1 : 0,
            gameActivated_.load(std::memory_order_acquire) ? 1 : 0);
    }
    pushSucceeded_.store(false, std::memory_order_release);
    return false;
}

inline bool ReflexLimiter::Sleep() {
    if (IsTranslationWrapperSuppressed()) {
        sleepSucceeded_.store(false, std::memory_order_release);
        return false;
    }
    auto forwardSleep = GetForwardSleep();
    if (!forwardSleep || !lastDevice_) {
        if (!loggedMissingSleepDevice_) {
            HookLog("ReflexLimiter: Sleep skipped (Sleep=%p, device=%p)", (void*)forwardSleep, lastDevice_);
            loggedMissingSleepDevice_ = true;
        }
        sleepSucceeded_.store(false, std::memory_order_release);
        return false;
    }

    loggedMissingSleepDevice_ = false;

    bool pushOk = PushFpsLimit();
    if (!pushOk && !gameActivated_.load(std::memory_order_acquire)) {
        static std::atomic<int> s_sleepSkippedAfterPushFailLogCount{0};
        const int skipCount = s_sleepSkippedAfterPushFailLogCount.fetch_add(1, std::memory_order_relaxed);
        if (skipCount < 5 || (skipCount % 300) == 0) {
            HookLogImportant(
                "ReflexLimiter: Sleep skipped after failed FPS-limit push (device=%p intervalUs=%u gameActive=0)",
                lastDevice_, targetIntervalUs_.load(std::memory_order_acquire));
        }
        sleepSucceeded_.store(false, std::memory_order_release);
        return false;
    }

    NvAPI_Status status = forwardSleep(lastDevice_);
    if (status == NVAPI_OK) {
        if (!pushOk && gameActivated_.load(std::memory_order_acquire)) {
            HookLog("ReflexLimiter: Sleep succeeded using game-managed SetSleepMode state");
        } else if (!ceOwnedSleepLogged_.exchange(true, std::memory_order_acq_rel)) {
            HookLogImportant("ReflexLimiter: CE-owned NvAPI Sleep succeeded (pushOk=%d intervalUs=%u)",
                             pushOk ? 1 : 0, targetIntervalUs_.load(std::memory_order_acquire));
        }
        sleepSucceeded_.store(true, std::memory_order_release);
        return true;
    }
    static std::atomic<int> s_sleepFailLogCount{0};
    const int failCount = s_sleepFailLogCount.fetch_add(1, std::memory_order_relaxed);
    if (failCount < 5 || (failCount % 300) == 0) {
        HookLogImportant("ReflexLimiter: Sleep failed (status=%d device=%p pushOk=%d gameActive=%d intervalUs=%u)",
                         status, lastDevice_, pushOk ? 1 : 0,
                         gameActivated_.load(std::memory_order_acquire) ? 1 : 0,
                         targetIntervalUs_.load(std::memory_order_acquire));
    }
    sleepSucceeded_.store(false, std::memory_order_release);
    return false;
}

inline void ReflexLimiter::Shutdown() {
    targetIntervalUs_.store(0, std::memory_order_release);
    pushSucceeded_.store(false, std::memory_order_release);
    sleepSucceeded_.store(false, std::memory_order_release);
    loggedMissingDevice_ = false;
    loggedMissingSleepDevice_ = false;
    DisableHybridPacing();
    hasLastSleepModeParams_.store(false, std::memory_order_release);
    ZeroMemory(&lastSleepModeParams_, sizeof(lastSleepModeParams_));
    gameActivated_.store(false, std::memory_order_release);
    lastDevice_ = nullptr;
    manualLimiterConfiguredOrActive_.store(false, std::memory_order_release);
    manualRearmBeforeNextPush_.store(false, std::memory_order_release);
    lastNativePacingSignalTick_.store(0, std::memory_order_release);
    lastGameSleepTick_.store(0, std::memory_order_release);
    gameSleepObserved_.store(false, std::memory_order_release);
    gameSleepCount_.store(0, std::memory_order_release);
    lastGameSleepThreadId_.store(0, std::memory_order_release);
    coalescedNestedGameSleepCount_.store(0, std::memory_order_release);
    unmatchedGameSleepBoundaryCount_.store(0, std::memory_order_release);
    lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    ceOwnedSleepLogged_.store(false, std::memory_order_release);
    // Cooperative dejection deliberately leaves code/IAT hooks resident.
    // Preserve every predecessor/trampoline and installed bit so a dormant
    // detour remains an exact forwarder and a later host can reactivate it.
}
