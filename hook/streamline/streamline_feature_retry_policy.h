#pragma once

#include <cstddef>
#include <cstdint>

namespace ce::streamline_runtime_policy {

inline constexpr uint32_t kMaxRuntimeReflexRetryAttempts = 6;
inline constexpr uint32_t kMaxInlineHookAttemptsPerTarget = 2;
inline constexpr int kReflexFeatureQueryUnavailableLimit = 3;

inline bool ShouldAttemptInlineHookOnTarget(const void* target, const void* failedTarget, uint32_t failedAttempts) {
    if (!target) {
        return false;
    }
    if (failedTarget == target && failedAttempts >= kMaxInlineHookAttemptsPerTarget) {
        return false;
    }
    return true;
}

inline bool IsReflexFeatureResolutionComplete(bool sleepHooked, bool setOptionsHooked, bool setConstantsHooked,
                                              uint32_t sleepFailedAttempts, uint32_t setOptionsFailedAttempts,
                                              uint32_t setConstantsFailedAttempts, int sleepUnavailableQueries,
                                              int setOptionsUnavailableQueries, int setConstantsUnavailableQueries) {
    const bool sleepDone = sleepHooked || sleepFailedAttempts >= kMaxInlineHookAttemptsPerTarget ||
                           sleepUnavailableQueries >= kReflexFeatureQueryUnavailableLimit;
    const bool setOptionsDone = setOptionsHooked || setOptionsFailedAttempts >= kMaxInlineHookAttemptsPerTarget ||
                                setOptionsUnavailableQueries >= kReflexFeatureQueryUnavailableLimit;
    const bool setConstantsDone = setConstantsHooked || setConstantsFailedAttempts >= kMaxInlineHookAttemptsPerTarget ||
                                  setConstantsUnavailableQueries >= kReflexFeatureQueryUnavailableLimit;
    return sleepDone && setOptionsDone && setConstantsDone;
}

inline bool IsPclFeatureQueryEligible(bool pclModuleLoaded, bool reflexModuleLoaded, bool reflexHooksReady) {
    // An interposer hook (e.g. OptiScaler) can serve kFeaturePCL even after
    // sl.pcl.dll was probed and unloaded, while sl.reflex.dll or Reflex hooks
    // remain active in the process.
    return pclModuleLoaded || reflexModuleLoaded || reflexHooksReady;
}

inline bool IsPclFeatureResolutionComplete(bool pclQueryEligible, bool pclHookReady, uint32_t pclFailedAttempts,
                                           int pclUnavailableQueries) {
    if (!pclQueryEligible) {
        return true;
    }
    return pclHookReady || pclFailedAttempts >= kMaxInlineHookAttemptsPerTarget ||
           pclUnavailableQueries >= kReflexFeatureQueryUnavailableLimit;
}

enum class CoResidentPclResult { kUnavailable, kFoundNotHooked, kHooked };

// Probes co-resident interposers in order. A candidate whose marker pointer
// cannot be hooked does not abort the scan or reset the unavailable counter;
// the next interposer is still tried.
template <typename QueryFn, typename HookFn>
inline CoResidentPclResult TryResolveCoResidentPclModules(const void* const* modules, size_t count,
                                                          QueryFn&& queryModule, HookFn&& hookMarker) {
    if (!modules || count == 0) {
        return CoResidentPclResult::kUnavailable;
    }
    bool foundCandidate = false;
    for (size_t i = 0; i < count; ++i) {
        void* marker = queryModule(modules[i]);
        if (!marker) {
            continue;
        }
        foundCandidate = true;
        if (hookMarker(modules[i], marker)) {
            return CoResidentPclResult::kHooked;
        }
    }
    return foundCandidate ? CoResidentPclResult::kFoundNotHooked : CoResidentPclResult::kUnavailable;
}

inline bool ShouldRetryRuntimeReflexResolution(bool reflexComplete, bool pclComplete, uint32_t retryAttempts,
                                               uint64_t nowMs, uint64_t lastRetryMs,
                                               uint64_t retryIntervalMs = 2500) {
    if (reflexComplete && pclComplete) {
        return false;
    }
    if (retryAttempts >= kMaxRuntimeReflexRetryAttempts) {
        return false;
    }
    if (lastRetryMs != 0 && nowMs >= lastRetryMs && (nowMs - lastRetryMs) < retryIntervalMs) {
        return false;
    }
    return true;
}

}  // namespace ce::streamline_runtime_policy
