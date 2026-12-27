#include "streamline_hook_internal.h"
#include "hook/runtime/hook_clock.h"
#include "streamline_feature_query_skip.h"
#include "streamline_interposer_takeover.h"

namespace {
constexpr size_t kMaxPinnedStreamlineFeatureQueryModules = 16;

// Pins an already-loaded module (refcount++) so it cannot be unmapped while CE calls into the
// Streamline runtime. Returns the same HMODULE on success, null when the module is gone.
//
// The pin resolves the module by ADDRESS, never by re-loading its path. A path-based
// LoadLibrary is not a pin: it is a fresh loader resolution that anything in the process can
// re-point — including CE's own runtime-override redirect, which rewrites every sl.* load to
// the configured override directory. Session 20260816_045933: pinning the live sl.interposer
// mapped the override copy as a SECOND instance, CE hooked that duplicate (overwriting the
// process-global forward pointers for slSetTag/slEvaluateFeature/slSetD3DDevice with
// trampolines into it), then freed it again because `pinned != module`. The live interposer's
// entry patches then forwarded into nothing, the game's Streamline calls became silent
// no-ops, and sl.dlss_g crashed on the uninitialised state six seconds later.
//
// GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS increments the reference count of exactly the mapped
// image that contains the address, so it cannot resolve to a different file and cannot load
// anything new.
HMODULE PinLoadedStreamlineModule(HMODULE module) {
    if (!module) {
        return nullptr;
    }
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(module), &pinned)) {
        return nullptr;
    }
    if (pinned != module) {
        if (pinned) {
            FreeLibrary(pinned);
        }
        return nullptr;
    }
    return pinned;
}

// Guards a proactive feature-function query against the Streamline runtime being torn down.
// dx12_fg_switch_test unloads Streamline plugins around sl.interposer when switching FG modes
// (sessions 20260812_042259 and 20260813_160845), so sl.interposer's slGetFeatureFunction can
// dispatch into an already-unmapped plugin -> DEP execute violation. The guard pins EVERY loaded
// sl.* module for the duration of the query, fails closed while a teardown is in flight, and
// rejects the query when a tracked sl.* unload started between the liveness check and the pins
// (generation counter).
class ScopedStreamlineFeatureQueryGuard {
public:
    explicit ScopedStreamlineFeatureQueryGuard(const char* featureModuleName, bool pinWithoutFeatureModule = false) {
        const bool requireFeatureModule = featureModuleName && featureModuleName[0];
        if (!requireFeatureModule && !pinWithoutFeatureModule) {
            return;
        }
        if (streamline_hook_g_StreamlineTeardownInFlight.load(std::memory_order_acquire)) {
            skip_ = Skip::TeardownInFlight;
            return;
        }
        const uint64_t generationBefore =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
        HMODULE featureModule = requireFeatureModule ? GetModuleHandleA(featureModuleName) : nullptr;
        HMODULE interposerModule =
            ce::streamline_interposer_takeover::ActiveInterposerOr(GetModuleHandleA("sl.interposer.dll"));
        if ((requireFeatureModule && !featureModule) || !interposerModule) {
            // No plugin / no interposer: nothing to resolve through yet.
            skip_ = (!requireFeatureModule || featureModule) ? Skip::NoInterposer : Skip::FeatureNotLoaded;
            return;
        }
        // Pin EVERY loaded Streamline runtime module, not only the interposer and the queried
        // feature plugin: sl.interposer's slGetFeatureFunction walks its registered plugin table,
        // and any unpinned sl.* plugin can be unmapped mid-query (session 20260813_160845
        // dispatched into unmapped memory while a Reflex query held only sl.reflex + interposer
        // pins). Pinning the full loaded set makes any dispatch target unable to unmap for the
        // duration of the query.
        HANDLE snapshot = INVALID_HANDLE_VALUE;
        MODULEENTRY32 entry = {};
        DWORD snapshotError = ERROR_SUCCESS;
        int snapshotAttempts = 0;
        bool failedOnFirstEntry = false;
        if (!OpenLoadedModuleSnapshotWithRetry(snapshot, entry, snapshotError, snapshotAttempts,
                                               failedOnFirstEntry)) {
            skip_ = Skip::SnapshotFailed;
            return;
        }
        bool interposerPinned = false;
        bool featureModulePinned = !requireFeatureModule;
        do {
            const char* moduleNameOrPath = entry.szExePath[0] != '\0' ? entry.szExePath : entry.szModule;
            if (!ce::streamline_runtime_policy::IsStreamlineModuleNameForFeatureHooking(moduleNameOrPath)) {
                continue;
            }
            if (pinCount_ >= kMaxPinnedStreamlineFeatureQueryModules) {
                ReleasePins();
                CloseHandle(snapshot);
                skip_ = Skip::PinCapacity;
                return;
            }
            HMODULE pinned = PinLoadedStreamlineModule(entry.hModule);
            if (!pinned) {
                ReleasePins();
                CloseHandle(snapshot);
                skip_ = Skip::PinFailed;
                return;
            }
            pins_[pinCount_++] = pinned;
            if (pinned == interposerModule) {
                interposerPinned = true;
            }
            if (requireFeatureModule && pinned == featureModule) {
                featureModulePinned = true;
            }
        } while (Module32Next(snapshot, &entry));
        CloseHandle(snapshot);
        if (!interposerPinned || !featureModulePinned) {
            ReleasePins();
            skip_ = Skip::NotListed;
            return;
        }
        if (streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) !=
            generationBefore) {
            // A teardown began between the liveness check and the pins; the pinned instances may
            // already be stale. Fail closed and let the next module-load retry re-attempt.
            ReleasePins();
            skip_ = Skip::UnloadRaced;
            return;
        }
        valid_ = true;
        skip_ = Skip::None;
    }

    ~ScopedStreamlineFeatureQueryGuard() {
        ReleasePins();
    }

    bool IsValid() const {
        return valid_;
    }

    ce::streamline_runtime_policy::FeatureQuerySkip SkipReason() const {
        return skip_;
    }

    size_t PinnedCount() const { return pinCount_; }
    const void* PinnedModule(size_t index) const { return index < pinCount_ ? pins_[index] : nullptr; }

private:
    void ReleasePins() {
        for (size_t i = 0; i < pinCount_; ++i) {
            FreeLibrary(pins_[i]);
            pins_[i] = nullptr;
        }
        pinCount_ = 0;
        valid_ = false;
    }

    using Skip = ce::streamline_runtime_policy::FeatureQuerySkip;

    HMODULE pins_[kMaxPinnedStreamlineFeatureQueryModules] = {};
    size_t pinCount_ = 0;
    bool valid_ = false;
    Skip skip_ = Skip::FeatureNotLoaded;
};

void LogSkippedFeatureResolution(const char* featureModuleName, const char* source,
                                 ce::streamline_runtime_policy::FeatureQuerySkip skip) {
    namespace policy = ce::streamline_runtime_policy;
    if (!policy::ShouldLogFeatureQuerySkip(skip)) {
        return;  // Not loaded yet: the next module load re-attempts.
    }
    static std::atomic<int> s_skipLogCount{0};
    const int logCount = s_skipLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 20 || (logCount % 100) == 0) {
        HookLogImportant(
            "Streamline Hook: Skipping %s feature resolution — %s (reason=%s featureModule=%s log=%d); the next "
            "module load re-attempts",
            source ? source : "proactive",
            policy::IsTeardownFeatureQuerySkip(skip) ? "Streamline runtime is unloading or already unloaded"
                                                     : "the Streamline modules could not be pinned for the query",
            policy::FeatureQuerySkipName(skip), featureModuleName ? featureModuleName : "unknown", logCount + 1);
    }
}
}  // namespace


bool MaybeHookDLSSGSetOptions(void*& streamline_hook_function,  bool fallbackToReturnedWrapper) {


    if (!streamline_hook_function) {
        return false;
    }
    NoteDLSSGApiProviderForTarget(streamline_hook_function);

    if (streamline_hook_function == reinterpret_cast<void*>(Hooked_slDLSSGSetOptions)) {
        streamline_hook_g_DLSSGSetOptionsHooked.store(true, std::memory_order_release);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(streamline_hook_g_FeatureHookMutex);
        if (!streamline_hook_g_DLSSGSetOptionsHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_DLSSGSetOptionsTarget.load(std::memory_order_acquire) != streamline_hook_function) {
            InstallInlineHookOnce(reinterpret_cast<void*>(streamline_hook_function), reinterpret_cast<void*>(Hooked_slDLSSGSetOptions),
                                  streamline_hook_g_Original_slDLSSGSetOptions, streamline_hook_g_DLSSGSetOptionsHooked, streamline_hook_g_DLSSGSetOptionsTarget,
                                  "slDLSSGSetOptions",
                                  &streamline_hook_g_DLSSGSetOptionsFailedTarget,
                                  &streamline_hook_g_DLSSGSetOptionsFailedAttempts);
            if (!streamline_hook_g_DLSSGSetOptionsHooked.load(std::memory_order_acquire)) {
                TryInstallFeatureImportFallbackForOwningModule(
                    streamline_hook_function, "slDLSSGSetOptions", reinterpret_cast<void*>(Hooked_slDLSSGSetOptions),
                    reinterpret_cast<void**>(&streamline_hook_g_Original_slDLSSGSetOptions),
                    streamline_hook_g_DLSSGSetOptionsImportFallbackAttemptedTarget, "slDLSSGSetOptions");
            }
        }
    }

    const bool hookReady = streamline_hook_g_DLSSGSetOptionsHooked.load(std::memory_order_acquire);
    if (fallbackToReturnedWrapper && streamline_hook_function != reinterpret_cast<void*>(Hooked_slDLSSGSetOptions)) {
        if (!GetCallableOriginalDLSSGSetOptions() && !hookReady && !streamline_hook_g_Original_slDLSSGSetOptions) {
            streamline_hook_g_Original_slDLSSGSetOptions = reinterpret_cast<PFN_slDLSSGSetOptions>(streamline_hook_function);
        }
        if (ce::streamline_runtime_policy::ShouldSubstituteReturnedStreamlineFeatureWrapper(
                fallbackToReturnedWrapper, hookReady, false, GetCallableOriginalDLSSGSetOptions() != nullptr)) {
            LogReturnedWrapperFallbackOnce(streamline_hook_g_DLSSGSetOptionsReturnedWrapperFallbackLogged, "slDLSSGSetOptions",
                                           streamline_hook_function, reinterpret_cast<void*>(Hooked_slDLSSGSetOptions), hookReady);
            streamline_hook_function = reinterpret_cast<void*>(Hooked_slDLSSGSetOptions);
            return true;
        }
    }

    return hookReady;

}


bool MaybeHookDLSSGGetState(void*& streamline_hook_function,  bool fallbackToReturnedWrapper) {


    if (!streamline_hook_function) {
        return false;
    }
    NoteDLSSGApiProviderForTarget(streamline_hook_function);

    if (streamline_hook_function == reinterpret_cast<void*>(Hooked_slDLSSGGetState)) {
        streamline_hook_g_DLSSGGetStateHooked.store(true, std::memory_order_release);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(streamline_hook_g_FeatureHookMutex);
        if (!streamline_hook_g_DLSSGGetStateHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_DLSSGGetStateTarget.load(std::memory_order_acquire) != streamline_hook_function) {
            InstallInlineHookOnce(reinterpret_cast<void*>(streamline_hook_function), reinterpret_cast<void*>(Hooked_slDLSSGGetState),
                                  streamline_hook_g_Original_slDLSSGGetState, streamline_hook_g_DLSSGGetStateHooked, streamline_hook_g_DLSSGGetStateTarget,
                                  "slDLSSGGetState",
                                  &streamline_hook_g_DLSSGGetStateFailedTarget,
                                  &streamline_hook_g_DLSSGGetStateFailedAttempts);
            if (!streamline_hook_g_DLSSGGetStateHooked.load(std::memory_order_acquire)) {
                TryInstallFeatureImportFallbackForOwningModule(
                    streamline_hook_function, "slDLSSGGetState", reinterpret_cast<void*>(Hooked_slDLSSGGetState),
                    reinterpret_cast<void**>(&streamline_hook_g_Original_slDLSSGGetState), streamline_hook_g_DLSSGGetStateImportFallbackAttemptedTarget,
                    "slDLSSGGetState");
            }
        }
    }

    const bool hookReady = streamline_hook_g_DLSSGGetStateHooked.load(std::memory_order_acquire);
    if (fallbackToReturnedWrapper && streamline_hook_function != reinterpret_cast<void*>(Hooked_slDLSSGGetState)) {
        if (!GetCallableOriginalDLSSGGetState() && !hookReady && !streamline_hook_g_Original_slDLSSGGetState) {
            streamline_hook_g_Original_slDLSSGGetState = reinterpret_cast<PFN_slDLSSGGetState>(streamline_hook_function);
        }
        if (ce::streamline_runtime_policy::ShouldSubstituteReturnedStreamlineFeatureWrapper(
                fallbackToReturnedWrapper, hookReady, false, GetCallableOriginalDLSSGGetState() != nullptr)) {
            LogReturnedWrapperFallbackOnce(streamline_hook_g_DLSSGGetStateReturnedWrapperFallbackLogged, "slDLSSGGetState", streamline_hook_function,
                                           reinterpret_cast<void*>(Hooked_slDLSSGGetState), hookReady);
            streamline_hook_function = reinterpret_cast<void*>(Hooked_slDLSSGGetState);
            return true;
        }
    }

    return hookReady;

}


bool MaybeHookReflexSleep(void*& streamline_hook_function,  bool fallbackToReturnedWrapper) {


    if (!streamline_hook_function) {
        return false;
    }

    if (streamline_hook_function == reinterpret_cast<void*>(Hooked_slReflexSleep)) {
        streamline_hook_g_ReflexSleepHooked.store(true, std::memory_order_release);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(streamline_hook_g_FeatureHookMutex);
        if (!streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_ReflexSleepTarget.load(std::memory_order_acquire) != streamline_hook_function) {
            InstallInlineHookOnce(reinterpret_cast<void*>(streamline_hook_function), reinterpret_cast<void*>(Hooked_slReflexSleep),
                                  streamline_hook_g_Original_slReflexSleep, streamline_hook_g_ReflexSleepHooked, streamline_hook_g_ReflexSleepTarget, "slReflexSleep",
                                  &streamline_hook_g_ReflexSleepFailedTarget,
                                  &streamline_hook_g_ReflexSleepFailedAttempts);
            if (!streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire)) {
                TryInstallFeatureImportFallbackForOwningModule(
                    streamline_hook_function, "slReflexSleep", reinterpret_cast<void*>(Hooked_slReflexSleep),
                    reinterpret_cast<void**>(&streamline_hook_g_Original_slReflexSleep), streamline_hook_g_ReflexSleepImportFallbackAttemptedTarget,
                    "slReflexSleep");
            }
        }
    }

    if (fallbackToReturnedWrapper && !streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire)) {
        if (!streamline_hook_g_Original_slReflexSleep) {
            streamline_hook_g_Original_slReflexSleep = reinterpret_cast<PFN_slReflexSleep>(streamline_hook_function);
        }
        LogReturnedWrapperFallbackOnce(streamline_hook_g_ReflexSleepReturnedWrapperFallbackLogged, "slReflexSleep", streamline_hook_function,
                                       reinterpret_cast<void*>(Hooked_slReflexSleep),
                                       streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire));
        streamline_hook_function = reinterpret_cast<void*>(Hooked_slReflexSleep);
        return true;
    }

    return streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire);

}


bool MaybeHookReflexSetOptions(void*& streamline_hook_function,  bool fallbackToReturnedWrapper) {


    if (!streamline_hook_function) {
        return false;
    }

    if (streamline_hook_function == reinterpret_cast<void*>(Hooked_slReflexSetOptions)) {
        streamline_hook_g_ReflexSetOptionsHooked.store(true, std::memory_order_release);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(streamline_hook_g_FeatureHookMutex);
        if (!streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_ReflexSetOptionsTarget.load(std::memory_order_acquire) != streamline_hook_function) {
            InstallInlineHookOnce(reinterpret_cast<void*>(streamline_hook_function), reinterpret_cast<void*>(Hooked_slReflexSetOptions),
                                  streamline_hook_g_Original_slReflexSetOptions, streamline_hook_g_ReflexSetOptionsHooked, streamline_hook_g_ReflexSetOptionsTarget,
                                  "slReflexSetOptions",
                                  &streamline_hook_g_ReflexSetOptionsFailedTarget,
                                  &streamline_hook_g_ReflexSetOptionsFailedAttempts);
            if (!streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire)) {
                TryInstallFeatureImportFallbackForOwningModule(
                    streamline_hook_function, "slReflexSetOptions", reinterpret_cast<void*>(Hooked_slReflexSetOptions),
                    reinterpret_cast<void**>(&streamline_hook_g_Original_slReflexSetOptions),
                    streamline_hook_g_ReflexSetOptionsImportFallbackAttemptedTarget, "slReflexSetOptions");
            }
        }
    }

    if (fallbackToReturnedWrapper && !streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire)) {
        if (!streamline_hook_g_Original_slReflexSetOptions) {
            streamline_hook_g_Original_slReflexSetOptions = reinterpret_cast<PFN_slReflexSetOptions>(streamline_hook_function);
        }
        LogReturnedWrapperFallbackOnce(streamline_hook_g_ReflexSetOptionsReturnedWrapperFallbackLogged, "slReflexSetOptions", streamline_hook_function,
                                       reinterpret_cast<void*>(Hooked_slReflexSetOptions),
                                       streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire));
        streamline_hook_function = reinterpret_cast<void*>(Hooked_slReflexSetOptions);
        return true;
    }

    return streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire);

}


bool MaybeHookReflexSetConstants(void*& streamline_hook_function,  bool fallbackToReturnedWrapper) {


    if (!streamline_hook_function) {
        return false;
    }

    if (streamline_hook_function == reinterpret_cast<void*>(Hooked_slReflexSetConstants)) {
        streamline_hook_g_ReflexSetConstantsHooked.store(true, std::memory_order_release);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(streamline_hook_g_FeatureHookMutex);
        if (!streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_ReflexSetConstantsTarget.load(std::memory_order_acquire) != streamline_hook_function) {
            InstallInlineHookOnce(reinterpret_cast<void*>(streamline_hook_function),
                                  reinterpret_cast<void*>(Hooked_slReflexSetConstants), streamline_hook_g_Original_slReflexSetConstants,
                                  streamline_hook_g_ReflexSetConstantsHooked, streamline_hook_g_ReflexSetConstantsTarget, "slReflexSetConstants",
                                  &streamline_hook_g_ReflexSetConstantsFailedTarget,
                                  &streamline_hook_g_ReflexSetConstantsFailedAttempts);
            if (!streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire)) {
                TryInstallFeatureImportFallbackForOwningModule(
                    streamline_hook_function, "slReflexSetConstants", reinterpret_cast<void*>(Hooked_slReflexSetConstants),
                    reinterpret_cast<void**>(&streamline_hook_g_Original_slReflexSetConstants),
                    streamline_hook_g_ReflexSetConstantsImportFallbackAttemptedTarget, "slReflexSetConstants");
            }
        }
    }

    if (fallbackToReturnedWrapper && !streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire)) {
        if (!streamline_hook_g_Original_slReflexSetConstants) {
            streamline_hook_g_Original_slReflexSetConstants = reinterpret_cast<PFN_slReflexSetConstants>(streamline_hook_function);
        }
        LogReturnedWrapperFallbackOnce(streamline_hook_g_ReflexSetConstantsReturnedWrapperFallbackLogged, "slReflexSetConstants",
                                       streamline_hook_function, reinterpret_cast<void*>(Hooked_slReflexSetConstants),
                                       streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire));
        streamline_hook_function = reinterpret_cast<void*>(Hooked_slReflexSetConstants);
        return true;
    }

    return streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire);
}

bool TryResolveDLSSGFeatureHooks(bool proactiveScan) {
    auto originalGetFeatureFunction = GetCallableOriginalGetFeatureFunction();
    if (!originalGetFeatureFunction) {
        return false;
    }
    if (streamline_hook_g_StreamlineTeardownInFlight.load(std::memory_order_acquire)) {
        return false;
    }
    // Function scope is intentional: every sl.* module must remain pinned until all
    // slGetFeatureFunction dispatches and returned-target validation below have finished.
    // Keeping this guard inside the conditional would destroy it before the first query.
    ScopedStreamlineFeatureQueryGuard teardownGuard(proactiveScan ? "sl.dlss_g.dll" : nullptr);
    if (proactiveScan) {
        // The HookThread's loaded-module scan can race with the app tearing the Streamline
        // runtime down (DLSS -> FSR switch): the interposer's slGetFeatureFunction dispatches
        // into sl.dlss_g, which the runtime unloads BEFORE the interposer (crash 20260812_042259:
        // DEP at a freed sl.dlss_g address from sl_interposer!slGetFeatureFunction+0x162). Pin
        // every Streamline module for the queries and fail closed when a teardown is in flight.
        if (!teardownGuard.IsValid()) {
            LogSkippedFeatureResolution("sl.dlss_g.dll", "DLSS-G", teardownGuard.SkipReason());
            return false;
        }
    } else if (!GetModuleHandleA("sl.dlss_g.dll")) {
        // Runtime-internal callers (no loader calls allowed): if the DLSS-G plugin is not
        // loaded there is nothing to resolve and the interposer query would be pointless (and,
        // with a stale plugin table, unsafe). GetModuleHandle is DllMain-safe.
        return false;
    }

    bool hookedAnything = false;

    if (!streamline_hook_g_DLSSGSetOptionsHooked.load(std::memory_order_acquire)) {
        void* streamline_hook_function = nullptr;
        const uint64_t queryGenerationBefore =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
        const slResult result = originalGetFeatureFunction(streamline_hook_kSLFeatureDLSSG, "slDLSSGSetOptions", streamline_hook_function);
        const bool teardownObservedDuringQuery =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != queryGenerationBefore;
        if (result == streamline_hook_kSlResultOk && streamline_hook_function && !teardownObservedDuringQuery &&
            DoesAddressBelongToLoadedModule(streamline_hook_function, nullptr, nullptr, 0, nullptr)) {
            const bool hooked = MaybeHookDLSSGSetOptions(streamline_hook_function, false);
            hookedAnything |= hooked;
            if (!hooked && !streamline_hook_g_DLSSGSetOptionsHooked.load(std::memory_order_acquire)) {
                LogProactiveFeatureHookGapOnce(streamline_hook_g_DLSSGSetOptionsProactiveFallbackLogged, "slDLSSGSetOptions", streamline_hook_function);
            }
        }
    }

    if (!streamline_hook_g_DLSSGGetStateHooked.load(std::memory_order_acquire)) {
        void* streamline_hook_function = nullptr;
        const uint64_t queryGenerationBefore =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
        const slResult result = originalGetFeatureFunction(streamline_hook_kSLFeatureDLSSG, "slDLSSGGetState", streamline_hook_function);
        const bool teardownObservedDuringQuery =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != queryGenerationBefore;
        if (result == streamline_hook_kSlResultOk && streamline_hook_function && !teardownObservedDuringQuery &&
            DoesAddressBelongToLoadedModule(streamline_hook_function, nullptr, nullptr, 0, nullptr)) {
            const bool hooked = MaybeHookDLSSGGetState(streamline_hook_function, false);
            hookedAnything |= hooked;
            if (!hooked && !streamline_hook_g_DLSSGGetStateHooked.load(std::memory_order_acquire)) {
                LogProactiveFeatureHookGapOnce(streamline_hook_g_DLSSGGetStateProactiveFallbackLogged, "slDLSSGGetState", streamline_hook_function);
            }
        }
    }

    return hookedAnything || streamline_hook_g_DLSSGSetOptionsHooked.load(std::memory_order_acquire) ||
           streamline_hook_g_DLSSGGetStateHooked.load(std::memory_order_acquire);
}

bool TryResolveReflexFeatureHooks(bool proactiveScan) {
    auto originalGetFeatureFunction = GetCallableOriginalGetFeatureFunction();
    if (!originalGetFeatureFunction) {
        return false;
    }
    if (streamline_hook_g_StreamlineTeardownInFlight.load(std::memory_order_acquire)) {
        return false;
    }
    // See the DLSS-G resolver: this guard must outlive every feature query in this function.
    ScopedStreamlineFeatureQueryGuard teardownGuard(proactiveScan ? "sl.reflex.dll" : nullptr);
    if (proactiveScan) {
        if (!teardownGuard.IsValid()) {
            LogSkippedFeatureResolution("sl.reflex.dll", "Reflex", teardownGuard.SkipReason());
            return false;
        }
    } else if (!GetModuleHandleA("sl.reflex.dll")) {
        return false;
    }

    bool hookedAnything = false;
    bool queriedSleep = false;
    bool queriedSetOptions = false;
    bool queriedSetConstants = false;
    slResult sleepResult = streamline_hook_kSlResultErrorInvalidState;
    slResult setOptionsResult = streamline_hook_kSlResultErrorInvalidState;

    slResult setConstantsResult = streamline_hook_kSlResultErrorInvalidState;
    void* sleepFunction = nullptr;
    void* setOptionsFunction = nullptr;
    void* setConstantsFunction = nullptr;

    if (!streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) &&
        streamline_hook_g_ReflexSleepUnavailableQueries.load(std::memory_order_acquire) <
            ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit) {
        queriedSleep = true;
        const uint64_t queryGenerationBefore =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
        sleepResult = originalGetFeatureFunction(streamline_hook_kSLFeatureReflex, "slReflexSleep", sleepFunction);
        const bool teardownObservedDuringQuery =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != queryGenerationBefore;
        if (sleepResult == streamline_hook_kSlResultOk && sleepFunction && !teardownObservedDuringQuery &&
            DoesAddressBelongToLoadedModule(sleepFunction, nullptr, nullptr, 0, nullptr)) {
            streamline_hook_g_ReflexSleepUnavailableQueries.store(0, std::memory_order_release);
            const bool hooked = MaybeHookReflexSleep(sleepFunction, false);
            hookedAnything |= hooked;
            if (!hooked && !streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire)) {
                LogProactiveFeatureHookGapOnce(streamline_hook_g_ReflexSleepProactiveFallbackLogged, "slReflexSleep", sleepFunction);
            }
        } else {
            streamline_hook_g_ReflexSleepUnavailableQueries.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    if (!streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) &&
        streamline_hook_g_ReflexSetOptionsUnavailableQueries.load(std::memory_order_acquire) <
            ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit) {
        queriedSetOptions = true;
        const uint64_t queryGenerationBefore =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
        setOptionsResult = originalGetFeatureFunction(streamline_hook_kSLFeatureReflex, "slReflexSetOptions", setOptionsFunction);
        const bool teardownObservedDuringQuery =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != queryGenerationBefore;
        if (setOptionsResult == streamline_hook_kSlResultOk && setOptionsFunction && !teardownObservedDuringQuery &&
            DoesAddressBelongToLoadedModule(setOptionsFunction, nullptr, nullptr, 0, nullptr)) {
            streamline_hook_g_ReflexSetOptionsUnavailableQueries.store(0, std::memory_order_release);
            const bool hooked = MaybeHookReflexSetOptions(setOptionsFunction, false);
            hookedAnything |= hooked;
            if (!hooked && !streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire)) {
                LogProactiveFeatureHookGapOnce(streamline_hook_g_ReflexSetOptionsProactiveFallbackLogged, "slReflexSetOptions",
                                               setOptionsFunction);
            }
        } else {
            streamline_hook_g_ReflexSetOptionsUnavailableQueries.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    if (!streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire) &&
        streamline_hook_g_ReflexSetConstantsUnavailableQueries.load(std::memory_order_acquire) <
            ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit) {
        queriedSetConstants = true;
        const uint64_t queryGenerationBefore =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
        setConstantsResult = originalGetFeatureFunction(streamline_hook_kSLFeatureReflex, "slReflexSetConstants", setConstantsFunction);
        const bool teardownObservedDuringQuery =
            streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != queryGenerationBefore;
        if (setConstantsResult == streamline_hook_kSlResultOk && setConstantsFunction && !teardownObservedDuringQuery &&
            DoesAddressBelongToLoadedModule(setConstantsFunction, nullptr, nullptr, 0, nullptr)) {
            streamline_hook_g_ReflexSetConstantsUnavailableQueries.store(0, std::memory_order_release);
            const bool hooked = MaybeHookReflexSetConstants(setConstantsFunction, false);
            hookedAnything |= hooked;
            if (!hooked && !streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire)) {
                LogProactiveFeatureHookGapOnce(streamline_hook_g_ReflexSetConstantsProactiveFallbackLogged, "slReflexSetConstants",
                                               setConstantsFunction);
            }
        } else {
            // The runtime never provides this export; bound the failed queries
            // so the late-inject retry loop does not re-scan forever.
            streamline_hook_g_ReflexSetConstantsUnavailableQueries.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    const bool hooksReady = hookedAnything || streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ||
                            streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ||
                            streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire);
    if (hooksReady) {
        static std::atomic<bool> s_loggedResolved{false};
        if (!s_loggedResolved.exchange(true, std::memory_order_acq_rel)) {
            HookLogImportant(
                "Streamline Hook: Reflex feature hooks resolved (sleepHooked=%d setOptionsHooked=%d "
                "setConstantsHooked=%d sleep=%p setOptions=%p setConstants=%p)",
                streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ? 1 : 0,
                streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ? 1 : 0,
                streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire) ? 1 : 0, sleepFunction, setOptionsFunction,
                setConstantsFunction);
        }
    } else if (queriedSleep || queriedSetOptions || queriedSetConstants) {
        static std::atomic<bool> s_loggedUnavailable{false};
        if (!s_loggedUnavailable.exchange(true, std::memory_order_acq_rel)) {
            HookLogImportant(
                "Streamline Hook: Reflex feature functions not available yet via slGetFeatureFunction "
                "(sleep: queried=%d result=%d ptr=%p, setOptions: queried=%d result=%d ptr=%p, "
                "setConstants: queried=%d result=%d ptr=%p)",
                queriedSleep ? 1 : 0, sleepResult, sleepFunction, queriedSetOptions ? 1 : 0, setOptionsResult,
                setOptionsFunction, queriedSetConstants ? 1 : 0, setConstantsResult, setConstantsFunction);
        }
    }

    return hooksReady;
}

bool TryResolvePCLFeatureHook(bool proactiveScan) {
    if (IsPCLSetMarkerHookReady())
        return true;
    if (streamline_hook_g_PCLUnavailableQueries.load(std::memory_order_acquire) >=
        ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit) {
        return false;
    }

    auto originalGetFeatureFunction = GetCallableOriginalGetFeatureFunction();
    if (!originalGetFeatureFunction ||
        streamline_hook_g_StreamlineTeardownInFlight.load(std::memory_order_acquire)) {
        return false;
    }

    const bool pclModuleLoaded = GetModuleHandleA("sl.pcl.dll") != nullptr;
    const bool reflexModuleLoaded = GetModuleHandleA("sl.reflex.dll") != nullptr;
    const bool reflexHooksReady =
        streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ||
        streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ||
        streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire);
    if (!ce::streamline_runtime_policy::IsPclFeatureQueryEligible(pclModuleLoaded, reflexModuleLoaded,
                                                                  reflexHooksReady)) {
        return false;
    }

    const char* guardModuleName = pclModuleLoaded ? "sl.pcl.dll" : (reflexModuleLoaded ? "sl.reflex.dll" : nullptr);
    ScopedStreamlineFeatureQueryGuard teardownGuard(proactiveScan ? guardModuleName : nullptr,
                                                    proactiveScan && !guardModuleName);
    if (proactiveScan) {
        if (!teardownGuard.IsValid()) {
            LogSkippedFeatureResolution(guardModuleName ? guardModuleName : "sl.interposer.dll", "PCL",
                                        teardownGuard.SkipReason());
            return false;
        }
    }

    void* markerFunction = nullptr;
    const uint64_t queryGenerationBefore =
        streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
    const slResult result =
        originalGetFeatureFunction(streamline_hook_kSLFeaturePCL, "slPCLSetMarker", markerFunction);
    const bool teardownObservedDuringQuery =
        streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != queryGenerationBefore;
    char ownerPath[MAX_PATH] = {};
    const bool inLoadedModule = markerFunction && !teardownObservedDuringQuery &&
                                DoesAddressBelongToLoadedModule(markerFunction, nullptr, ownerPath,
                                                                static_cast<DWORD>(sizeof(ownerPath)), nullptr);
    const HMODULE primaryInterposer =
        ce::streamline_interposer_takeover::ActiveInterposerOr(GetModuleHandleA("sl.interposer.dll"));
    if (result == streamline_hook_kSlResultOk && markerFunction && !teardownObservedDuringQuery && inLoadedModule) {
        const bool hooked = MaybeHookPCLSetMarker(markerFunction, false);
        const bool ready = hooked || IsPCLSetMarkerHookReady();
        if (ready)
            streamline_hook_g_PCLUnavailableQueries.store(0, std::memory_order_release);
        LogPCLFeatureResolutionAttempt(
            "primary", primaryInterposer, result, markerFunction, teardownObservedDuringQuery, inLoadedModule,
            ownerPath, ready ? 0 : streamline_hook_g_PCLUnavailableQueries.load(std::memory_order_acquire), ready);
        if (!ready)
            LogPCLProactiveFeatureHookGap(markerFunction);
        return ready;
    }

    // Streamline up to 2.2 has no PCL feature and serves the markers through Reflex.
    const bool reflexMarkerReady = TryResolveReflexSetMarkerHook();
    bool coResidentFoundCandidate = false;
    if (proactiveScan) {
        const void* pinnedModules[kMaxPinnedStreamlineFeatureQueryModules] = {};
        for (size_t i = 0; i < teardownGuard.PinnedCount(); ++i)
            pinnedModules[i] = teardownGuard.PinnedModule(i);
        const auto coResident =
            TryResolvePCLViaCoResidentInterposers(primaryInterposer, pinnedModules, teardownGuard.PinnedCount());
        if (coResident == ce::streamline_runtime_policy::CoResidentPclResult::kHooked)
            return true;
        coResidentFoundCandidate =
            coResident == ce::streamline_runtime_policy::CoResidentPclResult::kFoundNotHooked;
    }

    const int unavailable = coResidentFoundCandidate
                                ? streamline_hook_g_PCLUnavailableQueries.load(std::memory_order_acquire)
                                : streamline_hook_g_PCLUnavailableQueries.fetch_add(1, std::memory_order_acq_rel) + 1;
    LogPCLFeatureResolutionAttempt("primary", primaryInterposer, result, markerFunction, teardownObservedDuringQuery,
                                   inLoadedModule, ownerPath, unavailable, false);
    return reflexMarkerReady;
}

uint32_t QueryCapabilityMax(const slViewportHandle& viewport,  const slDLSSGOptions* streamline_hook_options) {
    if (!GetCallableOriginalDLSSGGetState() && !TryResolveDLSSGFeatureHooks()) {
        return 0;
    }
    auto originalGetState = GetCallableOriginalDLSSGGetState();
    if (!originalGetState) {
        return 0;
    }

    slDLSSGState state;
    const slResult result = originalGetState(viewport, state, streamline_hook_options);
    if (result != streamline_hook_kSlResultOk || state.numFramesToGenerateMax == 0) {
        return 0;
    }

    const uint32_t viewportKey = GetViewportKey(viewport);
    CacheCapabilityMax(viewportKey, state.numFramesToGenerateMax);
    return state.numFramesToGenerateMax;
}

bool AreReflexFeatureHooksComplete() {
    return ce::streamline_runtime_policy::IsReflexFeatureResolutionComplete(
        streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSleepFailedAttempts.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSetOptionsFailedAttempts.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSetConstantsFailedAttempts.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSleepUnavailableQueries.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSetOptionsUnavailableQueries.load(std::memory_order_acquire),
        streamline_hook_g_ReflexSetConstantsUnavailableQueries.load(std::memory_order_acquire));
}

void RetryResolveReflexFeatureHooksForRuntimeActivity(const char* source) {
    const bool reflexComplete = AreReflexFeatureHooksComplete();
    const bool pclComplete = IsPCLSetMarkerHookComplete();
    const uint64_t nowMs = ce::hook_clock::TickCount64();
    const uint64_t previousMs = streamline_hook_g_ReflexFeatureHookRetryLastMs.load(std::memory_order_acquire);
    const uint32_t currentAttempts = streamline_hook_g_RuntimeReflexRetryAttempts.load(std::memory_order_acquire);

    if (!ce::streamline_runtime_policy::ShouldRetryRuntimeReflexResolution(
            reflexComplete, pclComplete, currentAttempts, nowMs, previousMs)) {
        return;
    }

    ULONGLONG expectedMs = previousMs;
    if (!streamline_hook_g_ReflexFeatureHookRetryLastMs.compare_exchange_strong(
            expectedMs, nowMs, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return;
    }

    const uint32_t attemptIndex =
        streamline_hook_g_RuntimeReflexRetryAttempts.fetch_add(1, std::memory_order_acq_rel) + 1;

    const bool reflexModuleLoaded = GetModuleHandleA("sl.reflex.dll") != nullptr;
    bool foundModule = false;
    bool resolved = false;
    bool resolvedPCL = false;

    if (!reflexModuleLoaded) {
        foundModule = ScanLoadedStreamlineModules();
        resolved = streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ||
                   streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ||
                   streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire);
        resolvedPCL = IsPCLSetMarkerHookReady();
    } else {
        resolved = TryResolveReflexFeatureHooks();
        resolvedPCL = TryResolvePCLFeatureHook();
    }

    static std::atomic<int> s_lateReflexRetryLogCount{0};
    const int logCount = s_lateReflexRetryLogCount.fetch_add(1, std::memory_order_relaxed);
    if (resolved || resolvedPCL || logCount < 10 || (logCount % 24) == 0) {
        HookLogImportant(
            "Streamline Hook: Late Reflex feature hook retry during DLSSG runtime activity "
            "(source=%s attempt=%u/%u foundModule=%d resolved=%d pclResolved=%d sleepHooked=%d setOptionsHooked=%d "
            "setConstantsHooked=%d pclSetMarkerHooked=%d "
            "manualLimiter=%d targetIntervalUs=%u)",
            source ? source : "unknown", attemptIndex, ce::streamline_runtime_policy::kMaxRuntimeReflexRetryAttempts,
            foundModule ? 1 : 0, resolved ? 1 : 0, resolvedPCL ? 1 : 0,
            streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ? 1 : 0,
            streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ? 1 : 0,
            streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire) ? 1 : 0,
            IsPCLSetMarkerHookReady() ? 1 : 0,
            g_ReflexLimiter.IsManualLimiterConfiguredOrActive() ? 1 : 0, g_ReflexLimiter.GetTargetIntervalUs());
    }
}
