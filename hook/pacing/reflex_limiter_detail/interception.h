#pragma once

// Out-of-line ReflexLimiter member definitions: module classification, the NvAPI QueryInterface interception and the
// static NvAPI detours. Included by reflex_limiter.h after the class body and g_ReflexLimiter (split out of it on
// 2026-12-04 to stay under the 800-line ceiling; moved unchanged).

#include "hook/pacing/reflex_limiter.h"

inline bool ReflexLimiter::IsSystemModulePath(const char* path) {
    return ce::overlay_compat::detail::ContainsInsensitive(path, "\\system32\\") ||
           ce::overlay_compat::detail::ContainsInsensitive(path, "\\syswow64\\");
}

inline bool ReflexLimiter::IsCaptureHookModulePath(const char* path) {
    return ce::overlay_compat::detail::ContainsInsensitive(path, "capture_hook") ||
           ce::overlay_compat::detail::ContainsInsensitive(path, "d3d12_wrappers") ||
           ce::overlay_compat::detail::ContainsInsensitive(path, "vk_layer_ce_overlay");
}

inline void ReflexLimiter::SetManualLimiterConfiguredOrActive(bool configured) {
    const bool wasConfigured = manualLimiterConfiguredOrActive_.exchange(configured, std::memory_order_acq_rel);
    if (configured && !wasConfigured) {
        EnsureGameOwnedReflexHooks();
    }
}

inline bool ReflexLimiter::IsManualLimiterConfiguredOrActive() const {
    if (manualLimiterConfiguredOrActive_.load(std::memory_order_acquire)) {
        return true;
    }

#ifndef VK_LAYER_CE_OVERLAY
    auto sharedMemoryWantsManualReflex = [](SharedMemoryLayout* shm) {
        if (!shm) {
            return false;
        }
        constexpr uint32_t kNativeMode = static_cast<uint32_t>(LimiterMode::kNative);
        return ce::fps_limiter_policy::IsManualReflexLimiterConfigured(
            shm->fpsLimiter.GetGeneralEnabled(), shm->fpsLimiter.GetGeneralFps(),
            shm->fpsLimiter.GetGeneralLimiterMode(), shm->fpsLimiter.GetCaptureSyncEnabled(),
            shm->fpsLimiter.GetCaptureSyncLimiterMode(), kNativeMode);
    };

    if (sharedMemoryWantsManualReflex(GetHookSharedMemory())) {
        return true;
    }
    if (g_pLocalConfig) {
        const auto& fps = g_pLocalConfig->fpsLimiter;
        return ce::fps_limiter_policy::IsManualReflexLimiterConfigured(
            fps.generalEnabled, fps.generalFps, static_cast<uint32_t>(fps.generalLimiterMode), fps.captureSyncEnabled,
            static_cast<uint32_t>(fps.captureSyncLimiterMode), static_cast<uint32_t>(LimiterMode::kNative));
    }
#endif

    return false;
}

inline void ReflexLimiter::EnsureNvApiQueryInterfaceInterception() {
    // Wanted in this process; served the moment a device names a native implementation.
    // A wrapper forbids it outright (SuppressForTranslationWrapper drops the request).
    if (IsTranslationWrapperSuppressed()) {
        return;
    }
    queryInterfaceInterceptionRequested_.store(true, std::memory_order_release);
    // The consumer that wants this is often the first thing to run after the window in which the
    // layer had nothing to answer with: nvapi64.dll can load before the application creates its
    // Vulkan instance, and Init() is the only other place that asks. Asking here too means a name
    // that arrived since serves the request, instead of leaving it pending for the session. A
    // translation name answers this call by suppressing, and the install below then finds a fact
    // that is no longer native and leaves it alone.
    TryResolveImplementationFromVulkanLayer();
    InstallQueryInterfaceInterceptionIfWanted();
}

inline void ReflexLimiter::EnsureGameOwnedReflexHooks() {
#if REFLEX_IAT_HOOK_AVAILABLE
    // Only a known native implementation may be wrapped; its per-frame callers retry, so an
    // unknown fact needs no pending state here.
    if (GetImplementation() != Implementation::kNative) {
        return;
    }
    if (IsManualLimiterConfiguredOrActive()) {
        RegisterQueryInterfaceHook();
        if (origQueryInterface_ && !directQueryInterfaceHooked_) {
            void* trampoline = nullptr;
            struct QueryInterfacePublication {
                ReflexLimiter* limiter;
                PFN_NvAPI_QueryInterface fallback;
            } publication{this, origQueryInterface_};
            auto publishTrampoline = [](void* published, void* context) {
                if (!context)
                    return;
                auto* state = static_cast<QueryInterfacePublication*>(context);
                auto* limiter = state->limiter;
                limiter->directQueryInterfaceTrampoline_ =
                    reinterpret_cast<PFN_NvAPI_QueryInterface>(published);
                limiter->origQueryInterface_ = published ? limiter->directQueryInterfaceTrampoline_ : state->fallback;
                limiter->directQueryInterfaceHooked_ = published != nullptr;
            };
            if (InlineHook::InstallPublished(reinterpret_cast<void*>(origQueryInterface_),
                                             reinterpret_cast<void*>(&ReflexDetour_QueryInterface), &trampoline,
                                             publishTrampoline, &publication)) {
                HookLogImportant(
                    "ReflexLimiter: Inline hook installed on NvAPI_QueryInterface as IAT fallback "
                    "(trampoline=%p detour=%p orig=%p)",
                    trampoline, &ReflexDetour_QueryInterface, reinterpret_cast<void*>(origQueryInterface_));
            } else {
                static std::atomic<int> s_hookFailLog{0};
                if (s_hookFailLog.fetch_add(1, std::memory_order_relaxed) < 3) {
                    HookLogImportant("ReflexLimiter: Failed to install inline hook on NvAPI_QueryInterface");
                }
            }
        }
        EnsureNvAPIHooksInstalled();
    }
#endif
}

#if REFLEX_IAT_HOOK_AVAILABLE

inline void ReflexLimiter::RegisterQueryInterfaceHook() {
    static std::atomic<bool> s_dynamicHookRegistered{false};
    if (!s_dynamicHookRegistered.exchange(true, std::memory_order_acq_rel)) {
        IATHook::RegisterDynamicHook("nvapi_QueryInterface", reinterpret_cast<void*>(&ReflexDetour_QueryInterface),
                                     reinterpret_cast<void**>(&origQueryInterface_));
        IATHook::InitializeGetProcAddressHook();
        HookLogImportant("ReflexLimiter: Registered filtered nvapi_QueryInterface GetProcAddress hook");
    }

    HMODULE hNvApi64 = GetModuleHandleW(L"nvapi64.dll");
    if (hNvApi64 && !origQueryInterface_) {
        origQueryInterface_ =
            reinterpret_cast<PFN_NvAPI_QueryInterface>(GetProcAddress(hNvApi64, "nvapi_QueryInterface"));
    }

    static std::atomic<bool> s_iatPatchAttempted{false};
    const bool anyNvApiLoaded = hNvApi64 || GetModuleHandleW(L"nvapi.dll");
    if (anyNvApiLoaded && !s_iatPatchAttempted.exchange(true, std::memory_order_acq_rel)) {
        void* original = nullptr;
        const bool patched64 = IATHook::PatchIATAllModules(
            "nvapi64.dll", "nvapi_QueryInterface", reinterpret_cast<void*>(&ReflexDetour_QueryInterface), &original);
        if (original && !origQueryInterface_) {
            origQueryInterface_ = reinterpret_cast<PFN_NvAPI_QueryInterface>(original);
        }
        original = nullptr;
        const bool patched32 = IATHook::PatchIATAllModules(
            "nvapi.dll", "nvapi_QueryInterface", reinterpret_cast<void*>(&ReflexDetour_QueryInterface), &original);
        if (original && !origQueryInterface_) {
            origQueryInterface_ = reinterpret_cast<PFN_NvAPI_QueryInterface>(original);
        }
        HookLogImportant("ReflexLimiter: Filtered nvapi_QueryInterface IAT hook attempted (nvapi64=%d nvapi=%d)",
                         patched64 ? 1 : 0, patched32 ? 1 : 0);
    }
}

inline bool ReflexLimiter::ShouldReturnWrapperToCaller(const void* callerAddress, char* callerPath,
                                                       size_t callerPathLen, const char** reasonOut) const {
    if (callerPath && callerPathLen > 0) {
        callerPath[0] = '\0';
    }
    if (reasonOut) {
        *reasonOut = "unknown";
    }

    const bool haveCallerPath =
        ce::overlay_compat::TryGetModulePathFromCodeAddress(callerAddress, callerPath, callerPathLen);
    const bool callerIsStreamlineRuntime =
        haveCallerPath && (ce::overlay_compat::IsStreamlineFrameGenerationModulePath(callerPath) ||
                           ce::overlay_compat::IsFFXFrameGenerationModulePath(callerPath));
    const bool callerIsThirdPartyOverlay =
        haveCallerPath && ce::overlay_compat::IsThirdPartyOverlayModulePath(callerPath);
    const bool callerIsSystemModule = !haveCallerPath || IsSystemModulePath(callerPath);
    const bool callerIsCaptureHookModule = haveCallerPath && IsCaptureHookModulePath(callerPath);
    const bool manualReflex = IsManualLimiterConfiguredOrActive();
    const bool shouldReturnWrapper = ce::fps_limiter_policy::ShouldReturnNvApiReflexWrapper(
        manualReflex, callerIsStreamlineRuntime, callerIsThirdPartyOverlay, callerIsSystemModule,
        callerIsCaptureHookModule);

    if (reasonOut) {
        if (!manualReflex) {
            *reasonOut = "manual_reflex_off";
        } else if (callerIsStreamlineRuntime) {
            *reasonOut = "streamline_or_fg_runtime";
        } else if (callerIsThirdPartyOverlay) {
            *reasonOut = "third_party_overlay";
        } else if (callerIsSystemModule) {
            *reasonOut = haveCallerPath ? "system_module" : "unknown_caller";
        } else if (callerIsCaptureHookModule) {
            *reasonOut = "capture_hook_module";
        } else {
            *reasonOut = "game_caller";
        }
    }

    return shouldReturnWrapper;
}

inline void* __cdecl ReflexLimiter::ReflexDetour_QueryInterface(uint32_t functionId) {
    auto& limiter = g_ReflexLimiter;
    auto queryInterface = limiter.origQueryInterface_;
    if (!queryInterface || queryInterface == &ReflexDetour_QueryInterface) {
        return nullptr;
    }
    if (HookIsShuttingDown())
        return queryInterface(functionId);

    static thread_local bool s_insideQueryInterface = false;
    if (s_insideQueryInterface) {
        return queryInterface(functionId);
    }

    s_insideQueryInterface = true;
    void* result = queryInterface(functionId);
    s_insideQueryInterface = false;

    // This detour is the process-wide nvapi_QueryInterface resolution point, so
    // the DLSS driver-settings overrides plug in here rather than installing a
    // second hook on the same export. They only claim the DRS getter resolved
    // by a DLSS frame generation consumer, and only while at least one of
    // `dlss_fg_preset` / `dlss_fg_mode` / the multi-frame keys is configured.
    if (void* dlssDrsWrapper = ce::ngx_drs::MaybeWrapQueryInterface(functionId, result,
                                                                    __builtin_return_address(0))) {
        return dlssDrsWrapper;
    }
    // Flip metering a translation NVAPI lacks, carried to the Vulkan layer for a D3D12-on-Vulkan device.
    if (void* flipMetering = ce::flip_metering_bridge::MaybeAnswerQueryInterface(functionId, result,
                                                                                __builtin_return_address(0))) {
        return flipMetering;
    }

    if (functionId != NVAPI_ID_D3D_SetSleepMode && functionId != NVAPI_ID_D3D_Sleep) {
        return result;
    }

    if (functionId == NVAPI_ID_D3D_SetSleepMode && result && !limiter.origSetSleepMode_) {
        limiter.origSetSleepMode_ = reinterpret_cast<PFN_NvAPI_D3D_SetSleepMode>(result);
        limiter.realSetSleepModeForHook_ = limiter.origSetSleepMode_;
    } else if (functionId == NVAPI_ID_D3D_Sleep && result && !limiter.origSleep_) {
        limiter.origSleep_ = reinterpret_cast<PFN_NvAPI_D3D_Sleep>(result);
        limiter.realSleepForHook_ = limiter.origSleep_;
    }
    if (limiter.origSetSleepMode_ && limiter.origSleep_ && !limiter.available_.load(std::memory_order_acquire)) {
        limiter.available_.store(true, std::memory_order_release);
        HookLogImportant("ReflexLimiter: Ready through filtered nvapi_QueryInterface hook (SetSleepMode=%p, Sleep=%p)",
                         (void*)limiter.origSetSleepMode_, (void*)limiter.origSleep_);
    }
    if (!result) {
        return nullptr;
    }

    char callerPath[MAX_PATH] = {};
    const char* reason = nullptr;
    const void* callerAddress = __builtin_return_address(0);
    const bool returnWrapper =
        limiter.ShouldReturnWrapperToCaller(callerAddress, callerPath, sizeof(callerPath), &reason);

    if (returnWrapper) {
        static std::atomic<int> s_wrapperLogCount{0};
        const int logCount = s_wrapperLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 12) {
            HookLogImportant("ReflexLimiter: Returning %s wrapper from nvapi_QueryInterface to %s",
                             functionId == NVAPI_ID_D3D_SetSleepMode ? "SetSleepMode" : "Sleep",
                             callerPath[0] ? callerPath : "unknown");
        }
        return functionId == NVAPI_ID_D3D_SetSleepMode ? reinterpret_cast<void*>(&ReflexDetour_SetSleepMode)
                                                       : reinterpret_cast<void*>(&ReflexDetour_Sleep);
    }

    if (limiter.IsManualLimiterConfiguredOrActive()) {
        static std::atomic<int> s_passthroughLogCount{0};
        const int logCount = s_passthroughLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 12) {
            HookLogImportant("ReflexLimiter: Passing through %s nvapi_QueryInterface caller (%s, %s)",
                             functionId == NVAPI_ID_D3D_SetSleepMode ? "SetSleepMode" : "Sleep",
                             reason ? reason : "unknown", callerPath[0] ? callerPath : "unknown");
        }
    }

    return result;
}

#endif  // REFLEX_IAT_HOOK_AVAILABLE


// ============================================================================
// Static detour method definitions (after g_ReflexLimiter declaration)
// Only compiled in the Hook DLL build context.
// ============================================================================

#if REFLEX_IAT_HOOK_AVAILABLE

inline NvAPI_Status __cdecl ReflexLimiter::ReflexDetour_SetSleepMode(IUnknown* pDev,
                                                                     NV_SET_SLEEP_MODE_PARAMS* pParams) {
    auto& limiter = g_ReflexLimiter;

    auto forwardSetSleepMode = limiter.GetForwardSetSleepMode();
    if (!forwardSetSleepMode) {
        return NVAPI_ERROR;
    }
    if (HookIsShuttingDown())
        return forwardSetSleepMode(pDev, pParams);

    static thread_local bool s_InsideReflexSetSleepMode = false;
    if (s_InsideReflexSetSleepMode) {
        return forwardSetSleepMode(pDev, pParams);
    }

    s_InsideReflexSetSleepMode = true;
    NvAPI_Status status = limiter.InterceptSetSleepMode(pDev, pParams);
    s_InsideReflexSetSleepMode = false;

    // Reuse the shared interception path so the inline NvAPI detour also applies
    // our minimumIntervalUs override instead of only observing activation.
    return status;
}

inline NvAPI_Status __cdecl ReflexLimiter::ReflexDetour_Sleep(IUnknown* pDev) {
    auto& limiter = g_ReflexLimiter;

    auto forwardSleep = limiter.GetForwardSleep();
    if (!forwardSleep) {
        return NVAPI_ERROR;
    }
    if (HookIsShuttingDown())
        return forwardSleep(pDev);

    if (pDev && limiter.lastDevice_ != pDev) {
        limiter.lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    }
    limiter.lastDevice_ = pDev;

    static std::atomic<int> s_sleepInterceptLog{0};
    const int interceptLogCount = s_sleepInterceptLog.fetch_add(1, std::memory_order_relaxed);
    if (interceptLogCount < 10) {
        HookLogImportant(
            "ReflexLimiter: Sleep intercepted via inline hook (device=%p, forward=%p, directHooked=%d, "
            "sleepCount=%u, gameActivated=%d)",
            pDev, forwardSleep, limiter.directSleepHooked_ ? 1 : 0, limiter.GetGameSleepCount(),
            limiter.IsGameActivated() ? 1 : 0);
    }

    const bool ownsSleepBoundary = limiter.BeginGameSleepBoundary("NvAPI");

    NvAPI_Status status = forwardSleep(pDev);
    limiter.EndGameSleepBoundary(ownsSleepBoundary, status == NVAPI_OK, "NvAPI");
    if (status != NVAPI_OK) {
        static std::atomic<int> s_sleepFailLogCount{0};
        const int failCount = s_sleepFailLogCount.fetch_add(1, std::memory_order_relaxed);
        if (failCount < 5) {
            HookLogImportant("ReflexLimiter: NvAPI Sleep forward failed (status=%d)", status);
        }
    }
    return status;
}

#endif  // REFLEX_IAT_HOOK_AVAILABLE
