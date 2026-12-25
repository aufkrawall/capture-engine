#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "common/ipc/shared_defs.h"
#include "hook/fg/fg_runtime_state.h"
#include "hook/ngx/dlssg_health_policy.h"
#include "streamline_feature_retry_policy.h"

namespace ce::streamline_runtime_policy {

struct ViewportRuntimeUpdate {
    bool shouldUpdate = false;
    bool active = false;
    int multiplier = 0;
    uint32_t generatedFrames = 0;
    uint32_t capabilityMax = 0;
};

struct GetStateRuntimeEvaluation {
    ViewportRuntimeUpdate update;
    bool suppressedFreshActivation = false;
};

struct CombinedRuntimeSignalUpdate {
    bool effectiveActive = false;
    int effectiveMultiplier = 0;
    bool deferredOffDuringStartupWindow = false;
    bool freshActivationEdge = false;
    bool shouldExtendStartupTransitionWindow = false;
};

struct ReflexFrameLimitForwarding {
    uint32_t frameLimitUs = 0;
    bool overrideApplied = false;
};

struct VulkanFifoPresentModeOverride {
    int32_t presentMode = 0;
    bool overrideApplied = false;
};

struct ObserverOnlyHeuristicCleanup {
    bool clearRecentTeardownGrace = false;
    bool seedRecentTeardownGrace = false;
    bool resetQueueChangeHeuristic = false;
    bool clearHeuristicFSR = false;
    bool clearNvidiaSmoothMotion = false;
};

inline bool IsDLSSGModeEnabled(uint32_t mode) {
    return mode != 0;
}

inline bool IsStreamlineReflexLowLatencyModeEnabled(int32_t mode) {
    return mode > 0;
}

inline bool IsStreamlineReflexFrameLimitActive(uint32_t frameLimitUs) {
    return frameLimitUs > 0;
}

inline bool IsStreamlineReflexPacingSignalActive(int32_t mode, uint32_t frameLimitUs) {
    return IsStreamlineReflexLowLatencyModeEnabled(mode) || IsStreamlineReflexFrameLimitActive(frameLimitUs);
}

inline bool ShouldArmConfirmedDLSSReflexSuspendIntent(bool reflexDeactivationEdge, bool dlssFGApiActive,
                                                      bool streamlineFGRunning, bool postSLConfirmedRendering,
                                                      bool startupActivationPending,
                                                      bool postSLActiveButUnconfirmed) {
    // Once the current DLSS-G epoch has produced a confirmed PostSL render, a
    // game-owned Reflex OFF edge is the runtime's suspend intent even if CE's
    // bookkeeping is still settling. Keeping DLSS-G active without Reflex can
    // expose Streamline's REFLEX-NOT-DETECTED debug output. Pre-confirmation
    // Reflex churn remains protected.
    return reflexDeactivationEdge && dlssFGApiActive && streamlineFGRunning && postSLConfirmedRendering &&
           !startupActivationPending && !postSLActiveButUnconfirmed;
}

inline bool ShouldAcceptInactiveStreamlineSignalAfterConfirmedReflexSuspend(bool confirmedReflexSuspendPending,
                                                                            bool requestedInactive,
                                                                            bool previousStreamlineSignalActive) {
    // Consume only an actual active -> inactive runtime edge. A later Reflex ON
    // clears the pending intent, so it cannot weaken a future startup guard.
    return confirmedReflexSuspendPending && requestedInactive && previousStreamlineSignalActive;
}

inline char ToLowerAscii(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

inline size_t StringLength(const char* value) {
    if (!value) {
        return 0;
    }

    size_t length = 0;
    while (value[length] != '\0') {
        ++length;
    }
    return length;
}

inline bool EqualsIgnoreCaseAscii(const char* lhs, const char* rhs) {
    if (!lhs || !rhs) {
        return false;
    }

    while (*lhs != '\0' && *rhs != '\0') {
        if (ToLowerAscii(*lhs) != ToLowerAscii(*rhs)) {
            return false;
        }
        ++lhs;
        ++rhs;
    }

    return *lhs == '\0' && *rhs == '\0';
}

inline VulkanFifoPresentModeOverride ResolveVulkanFifoPresentModeOverride(const char* configuredVsyncMode,
                                                                          int32_t incomingPresentMode) {
    // VkPresentModeKHR values are ABI constants. Keep this policy independent
    // of the Vulkan SDK so the unit test can prove the upstream Streamline
    // decision without pulling platform headers into the policy layer.
    constexpr int32_t kFifoPresentMode = 2;
    VulkanFifoPresentModeOverride decision{incomingPresentMode, false};
    if (EqualsIgnoreCaseAscii(configuredVsyncMode, "fifo") && incomingPresentMode != kFifoPresentMode) {
        decision.presentMode = kFifoPresentMode;
        decision.overrideApplied = true;
    }
    return decision;
}

inline bool HasPrefixIgnoreCaseAscii(const char* value, const char* prefix) {
    if (!value || !prefix) {
        return false;
    }

    while (*prefix != '\0') {
        if (*value == '\0' || ToLowerAscii(*value) != ToLowerAscii(*prefix)) {
            return false;
        }
        ++value;
        ++prefix;
    }
    return true;
}

inline bool HasSuffixIgnoreCaseAscii(const char* value, const char* suffix) {
    if (!value || !suffix) {
        return false;
    }

    const size_t valueLength = StringLength(value);
    const size_t suffixLength = StringLength(suffix);
    if (valueLength < suffixLength) {
        return false;
    }

    return EqualsIgnoreCaseAscii(value + valueLength - suffixLength, suffix);
}

inline const char* PathBaseName(const char* moduleNameOrPath) {
    if (!moduleNameOrPath) {
        return nullptr;
    }

    const char* baseName = moduleNameOrPath;
    for (const char* cursor = moduleNameOrPath; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' || *cursor == '/') {
            baseName = cursor + 1;
        }
    }
    return baseName;
}

inline bool IsStreamlineModuleNameForFeatureHooking(const char* moduleNameOrPath) {
    const char* baseName = PathBaseName(moduleNameOrPath);
    const size_t baseNameLength = StringLength(baseName);
    return baseNameLength > 7 && HasPrefixIgnoreCaseAscii(baseName, "sl.") &&
           HasSuffixIgnoreCaseAscii(baseName, ".dll");
}

inline bool IsStreamlineCoreModuleName(const char* moduleNameOrPath) {
    const char* baseName = PathBaseName(moduleNameOrPath);
    return EqualsIgnoreCaseAscii(baseName, "sl.interposer.dll") || EqualsIgnoreCaseAscii(baseName, "sl.common.dll");
}

inline bool ShouldInspectStreamlineModuleOnLoad(const char* moduleNameOrPath) {
    return IsStreamlineModuleNameForFeatureHooking(moduleNameOrPath);
}

// Games can fully unload and reload the Streamline stack when toggling DLSS
// FG off/on (dx12_fg_switch_test crash 20260612_003407: the reloaded
// sl.common landed inside the address range of the previous generation's
// sl.interposer, so stale trampolines jumped mid-instruction into the wrong
// module). Every sl.* unload must invalidate the hook slots that belong to
// the departing module generation.
inline bool ShouldInvalidateStreamlineHooksOnModuleUnload(const char* moduleBaseName) {
    return IsStreamlineModuleNameForFeatureHooking(moduleBaseName);
}

// A hook slot belongs to an unloaded module generation when its patched
// target or its saved original/export pointer lies inside the unloaded
// image range. Saved originals that are CE trampolines live in CE's pool
// and are matched through the target instead.
inline bool IsStreamlineHookSlotInvalidatedByModuleUnload(const void* hookTarget, const void* savedOriginal,
                                                          const void* unloadedModuleBase,
                                                          size_t unloadedModuleSizeBytes) {
    if (!unloadedModuleBase || unloadedModuleSizeBytes == 0) {
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(unloadedModuleBase);
    const uintptr_t end = base + unloadedModuleSizeBytes;
    const uintptr_t target = reinterpret_cast<uintptr_t>(hookTarget);
    const uintptr_t original = reinterpret_cast<uintptr_t>(savedOriginal);
    return (hookTarget && target >= base && target < end) || (savedOriginal && original >= base && original < end);
}

// Load-time self-heal for the same reload family: when a core Streamline
// module name arrives again while the installed-module mask still claims it
// is hooked, the stored core targets must belong to the arriving instance.
// If none do, the mask refers to a previous unloaded generation and the
// module must be re-hooked (covers environments where the unload
// notification could not be registered).
inline bool IsInstalledStreamlineModuleMaskStaleForReloadedModule(bool moduleMaskClaimsInstalled,
                                                                  bool anyCoreHookTargetWithinModule) {
    return moduleMaskClaimsInstalled && !anyCoreHookTargetWithinModule;
}

// CE forwards each Streamline export through ONE process-global original
// pointer, so a hook slot can serve exactly one live target at a time.
//
// When a SECOND live instance of the same export exists — a duplicate module
// image, or two core modules exporting the same symbol — installing on the
// newcomer overwrites that forward pointer with a trampoline into the OTHER
// image, and the first instance's entry patch then dispatches the game's calls
// into a foreign Streamline runtime with its own uninitialised plugin state.
// When the duplicate is unloaded again the slot is invalidated to null and the
// hooks degrade further into silent no-ops (Cyberpunk 20260816_045933:
// slSetTag/slEvaluateFeature/slSetD3DDevice all returned kSlResultErrorInvalidState
// without ever reaching Streamline, and sl.dlss_g dereferenced null).
//
// Retargeting is therefore allowed only when the installed target no longer
// belongs to a loaded module, i.e. an ordinary unload/reload generation.
inline bool ShouldRetargetStreamlineHookSlot(bool slotInstalled, const void* installedTarget, const void* newTarget,
                                             bool installedTargetStillLoaded) {
    if (!slotInstalled || !installedTarget) {
        return true;
    }
    if (installedTarget == newTarget) {
        return true;
    }
    return !installedTargetStillLoaded;
}

inline bool ShouldHookStreamlineCoreExportsOnLoad(const char* moduleNameOrPath) {
    return IsStreamlineCoreModuleName(moduleNameOrPath);
}

inline bool IsStreamlineDLSSGFeatureModuleName(const char* moduleNameOrPath) {
    return EqualsIgnoreCaseAscii(PathBaseName(moduleNameOrPath), "sl.dlss_g.dll");
}

inline bool IsStreamlineReflexFeatureModuleName(const char* moduleNameOrPath) {
    return EqualsIgnoreCaseAscii(PathBaseName(moduleNameOrPath), "sl.reflex.dll");
}

inline bool IsStreamlineDLSSGFeatureFunctionName(const char* functionName) {
    return EqualsIgnoreCaseAscii(functionName, "slDLSSGSetOptions") ||
           EqualsIgnoreCaseAscii(functionName, "slDLSSGGetState");
}

inline bool IsStreamlineReflexFeatureFunctionName(const char* functionName) {
    return EqualsIgnoreCaseAscii(functionName, "slReflexSleep") ||
           EqualsIgnoreCaseAscii(functionName, "slReflexSetOptions") ||
           EqualsIgnoreCaseAscii(functionName, "slReflexSetConstants");
}

inline bool ShouldHookStreamlineFeatureExportOnLoad(const char* functionName, const char* moduleNameOrPath) {
    if (IsStreamlineDLSSGFeatureFunctionName(functionName)) {
        return IsStreamlineDLSSGFeatureModuleName(moduleNameOrPath);
    }
    if (IsStreamlineReflexFeatureFunctionName(functionName)) {
        return IsStreamlineReflexFeatureModuleName(moduleNameOrPath);
    }
    return false;
}

inline bool ShouldAllowReturnedStreamlineWrapperFallbackForCaller(bool callerIsThirdPartyOverlay) {
    // Third-party overlays and ReShade add-ons (e.g. ReLimiter) query
    // slGetFeatureFunction to locate and hook the real sl.*.dll plugin exports
    // and identify the plugin image range. Never hand them a CE wrapper pointer.
    return !callerIsThirdPartyOverlay;
}

inline bool ShouldSubstituteReturnedStreamlineFeatureWrapper(bool fallbackRequested, bool inlineHookReady,
                                                             bool returnedFunctionIsWrapper,
                                                             bool originalCallableAvailable) {
    // Only fall back to returning CE's wrapper when the direct inline hook on
    // the real Streamline feature export did not install. Returning a CE
    // wrapper when the inline hook is already live hides the real sl.*.dll
    // module from co-resident tools and causes game calls to jump straight into
    // CE's detour/trampoline, bypassing any peer hook chained at the real entry.
    return fallbackRequested && !inlineHookReady && !returnedFunctionIsWrapper && originalCallableAvailable;
}

inline bool ShouldDeferStreamlineFeatureLookupDuringModuleLoad(bool loadedModuleIsStreamline) {
    // slInit loads plugin DLLs while Streamline's plugin manager is still
    // mutating internal state. Calling slGetFeatureFunction/slGetPluginFunction
    // from CE's loader notification can re-enter that manager and destabilize
    // the runtime. Direct export/IAT hooks are safe here; feature lookup is
    // retried from normal Streamline API calls such as slSetD3DDevice or the
    // app's own slGetFeatureFunction calls.
    return loadedModuleIsStreamline;
}

inline bool ShouldForwardSavedStreamlineOriginal(bool hasOriginal, bool validationAddressBelongsToLoadedModule) {
    return hasOriginal && validationAddressBelongsToLoadedModule;
}

inline bool IsRetryableLoadedModuleSnapshotError(uint32_t error) {
    // Toolhelp module snapshots can transiently fail while another thread is
    // loading/unloading a DLL. Windows reports that race as ERROR_BAD_LENGTH.
    return error == 24u;
}

inline bool ShouldOverrideStreamlineReflexFrameLimit(uint32_t targetIntervalUs) {
    return targetIntervalUs > 0;
}

inline ReflexFrameLimitForwarding ResolveStreamlineReflexFrameLimitForwarding(uint32_t incomingFrameLimitUs,
                                                                              uint32_t targetIntervalUs) {
    ReflexFrameLimitForwarding forwarding;
    forwarding.frameLimitUs =
        ShouldOverrideStreamlineReflexFrameLimit(targetIntervalUs) ? targetIntervalUs : incomingFrameLimitUs;
    forwarding.overrideApplied = forwarding.frameLimitUs != incomingFrameLimitUs;
    return forwarding;
}

inline int ResolveDLSSFGMultiplier(bool active, uint32_t requestedGeneratedFrames) {
    if (!active) {
        return 0;
    }

    const int multiplier = StreamlineGeneratedFramesToDLSSFGMultiplier(requestedGeneratedFrames);
    return multiplier > 0 ? multiplier : 2;
}

// The configured factor is the factor CE forwards to Streamline/NGX, so it is
// also the useful user-facing factor while Streamline is only half armed. Some
// integrations initially report their default 2x request and do not expose the
// overridden MFG factor until CreateFeature in the main menu. Clamp against a
// known runtime capability, but otherwise publish the configured intent rather
// than showing a misleading transient 2x status.
inline int ResolvePublishedDLSSFGMultiplier(bool active, int runtimeMultiplier,
                                            int configuredMultiplier,
                                            uint32_t capabilityMaxGeneratedFrames,
                                            int explicitViewportMultiplier = 0) {
    if (!active) {
        return 0;
    }

    int publishedMultiplier = std::clamp(runtimeMultiplier, 2, kMaxDLSSFGMultiplier);
    // A GetState call may pass a default-initialized options structure even
    // while the last SetOptions request for this viewport is higher.
    if (publishedMultiplier == 2 && explicitViewportMultiplier > 2) {
        publishedMultiplier = explicitViewportMultiplier;
    }
    if (NormalizeDLSSFGFactor(configuredMultiplier) > 0) {
        publishedMultiplier = configuredMultiplier;
    }
    if (capabilityMaxGeneratedFrames > 0) {
        const int capabilityMultiplier =
            std::clamp(static_cast<int>(capabilityMaxGeneratedFrames) + 1, 2, kMaxDLSSFGMultiplier);
        publishedMultiplier = std::min(publishedMultiplier, capabilityMultiplier);
    }
    return publishedMultiplier;
}

inline uint32_t ResolveDLSSFGGeneratedFrames(bool active, uint32_t requestedGeneratedFrames, int multiplier) {
    if (!active) {
        return 0;
    }

    return requestedGeneratedFrames > 0 ? requestedGeneratedFrames : DLSSFGMultiplierToGeneratedFrames(multiplier);
}

inline ViewportRuntimeUpdate BuildViewportRuntimeUpdateFromRequestedOptions(bool callSucceeded, bool hasOptions,
                                                                            uint32_t mode,
                                                                            uint32_t requestedGeneratedFrames,
                                                                            uint32_t capabilityMax) {
    ViewportRuntimeUpdate update;
    update.capabilityMax = capabilityMax;
    if (!callSucceeded || !hasOptions) {
        return update;
    }

    update.shouldUpdate = true;
    update.active = IsDLSSGModeEnabled(mode);
    update.multiplier = ResolveDLSSFGMultiplier(update.active, requestedGeneratedFrames);
    update.generatedFrames = ResolveDLSSFGGeneratedFrames(update.active, requestedGeneratedFrames, update.multiplier);
    return update;
}

inline bool ShouldApplyViewportRuntimeUpdateFromSetOptions(bool callSucceeded, bool setOptionsCallSuppressed) {
    // If CE intentionally swallowed a stale startup OFF request, Streamline never
    // observed that disable edge. Keep CE's own viewport/runtime reduction aligned
    // with the runtime's real live state instead of self-tearing the startup down
    // from local bookkeeping alone.
    return callSucceeded && !setOptionsCallSuppressed;
}

inline bool ShouldClearAllViewportRuntimeStatesForSetOptionsDisable(bool callSucceeded, bool setOptionsCallSuppressed,
                                                                    uint32_t mode) {
    return ShouldApplyViewportRuntimeUpdateFromSetOptions(callSucceeded, setOptionsCallSuppressed) &&
           !IsDLSSGModeEnabled(mode);
}

inline ViewportRuntimeUpdate BuildViewportRuntimeUpdateFromGetState(
    bool callSucceeded, bool hasOptions, bool viewportWasActive, bool hasRuntimeFenceEvidence,
    bool suppressNewActivation, uint32_t mode, uint32_t requestedGeneratedFrames, uint32_t capabilityMax) {
    ViewportRuntimeUpdate update;
    update.capabilityMax = capabilityMax;
    if (!callSucceeded || !hasOptions) {
        return update;
    }

    const bool active = IsDLSSGModeEnabled(mode);
    if (active && !viewportWasActive && (suppressNewActivation || !hasRuntimeFenceEvidence)) {
        return update;
    }

    update.shouldUpdate = true;
    update.active = active;
    update.multiplier = ResolveDLSSFGMultiplier(active, requestedGeneratedFrames);
    update.generatedFrames = ResolveDLSSFGGeneratedFrames(active, requestedGeneratedFrames, update.multiplier);
    return update;
}

inline GetStateRuntimeEvaluation EvaluateViewportRuntimeUpdateFromGetState(
    bool callSucceeded, bool hasOptions, bool viewportWasActive, bool hasRuntimeFenceEvidence,
    bool suppressNewActivation, uint32_t mode, uint32_t requestedGeneratedFrames, uint32_t capabilityMax) {
    GetStateRuntimeEvaluation evaluation;
    evaluation.update =
        BuildViewportRuntimeUpdateFromGetState(callSucceeded, hasOptions, viewportWasActive, hasRuntimeFenceEvidence,
                                               suppressNewActivation, mode, requestedGeneratedFrames, capabilityMax);

    const bool attemptedFreshActivation = callSucceeded && hasOptions && IsDLSSGModeEnabled(mode) && !viewportWasActive;
    evaluation.suppressedFreshActivation =
        attemptedFreshActivation && suppressNewActivation && !evaluation.update.shouldUpdate;
    return evaluation;
}

inline bool ShouldClearAllViewportRuntimeStatesForGetStateDisable(bool callSucceeded, bool hasOptions,
                                                                  bool hasRuntimeFenceEvidence, uint32_t mode,
                                                                  uint32_t capabilityMax) {
    // A disabled GetState with both a valid DLSSG state read and runtime fence evidence is an
    // authoritative menu/runtime readback, not just an inactive sibling viewport probe.
    return callSucceeded && hasOptions && hasRuntimeFenceEvidence && capabilityMax > 0 && !IsDLSSGModeEnabled(mode);
}

inline bool ShouldSuppressFreshGetStateActivationWhileRuntimeInactive(bool persistentSetOptionsBlock,
                                                                      bool startupTransitionWindowActive,
                                                                      ce::fg_runtime::RuntimeMode runtimeMode) {
    const bool runtimeStillInactive =
        runtimeMode == ce::fg_runtime::RuntimeMode::kStreamlineNoFG || runtimeMode == ce::fg_runtime::RuntimeMode::kOff;
    return runtimeStillInactive && (persistentSetOptionsBlock || startupTransitionWindowActive);
}

inline bool ShouldSuppressFreshGetStateActivationDuringUnsafePostFSRComeback(bool blockUntilSafePostFSRBootstrapPath,
                                                                             bool safePostFSRBootstrapPath,
                                                                             ce::fg_runtime::RuntimeMode runtimeMode) {
    const bool runtimeStillInactive =
        runtimeMode == ce::fg_runtime::RuntimeMode::kStreamlineNoFG || runtimeMode == ce::fg_runtime::RuntimeMode::kOff;
    return runtimeStillInactive && blockUntilSafePostFSRBootstrapPath && !safePostFSRBootstrapPath;
}

// Bounding the persistent GetState-only reactivation block. The block is the
// same unbounded-latch class as the retired 2026-09-03 protected-FFX startup
// latch: a game that re-enables DLSS-G through GetState-visible state only
// (options passed to slDLSSGGetState, no explicit slDLSSGSetOptions enable)
// never clears it, so the overlay reports no/stale FG while frames generate and
// the manual limiter runs at base cadence against generated output. The bound is
// the generation evidence sl.dlss_g already publishes in DLSSGState: while
// frames really generate, the inputs-completion fence value and the
// frames-presented count advance sample over sample; in the documented
// ON-but-not-interpolating state (session 20260702_094955: optionsMode=on,
// presented==1, no fps gain) they freeze, and keeping the block there is
// correct.
inline bool IsDLSSGGenerationEvidenceAdvancing(bool hasPreviousSample, uint64_t previousFenceValue, uint64_t fenceValue,
                                               uint32_t previousFramesPresented, uint32_t framesPresented) {
    if (!hasPreviousSample) {
        return false;
    }
    return fenceValue > previousFenceValue || framesPresented > previousFramesPresented;
}

inline uint32_t UpdateGetStateOnlyBlockGenerationEvidenceStreak(bool generationEvidenceAdvancing,
                                                                uint32_t previousStreak) {
    // A frozen sample resets the streak: the retire must reflect CURRENT
    // generation, not an accumulated historical one.
    return generationEvidenceAdvancing ? previousStreak + 1 : 0;
}

inline bool ShouldRetireGetStateOnlyReactivationBlockForSustainedGeneration(bool blockArmed, bool callSucceeded,
                                                                            bool optionsRequestActive,
                                                                            bool hasRuntimeFenceEvidence,
                                                                            uint32_t advancingSampleStreak,
                                                                            uint32_t requiredAdvancingSamples) {
    // Only a real ON request with observable runtime fence evidence retires the
    // block; an idle/OFF runtime must leave the suppression in place until an
    // explicit SetOptions enable (or FFX takeover/shutdown) clears it.
    return blockArmed && callSucceeded && optionsRequestActive && hasRuntimeFenceEvidence &&
           advancingSampleStreak >= requiredAdvancingSamples;
}

inline bool ShouldArmStartupTransitionWindowOnFreshActiveSignal(bool active, bool previousSignal) {
    // The startup transition window is only for fresh activation churn around a
    // real handoff/enable edge. Keeping it refreshed by every later active
    // GetState/SetOptions poll causes startup-only OFF deferral to leak into
    // normal steady-state DLSS FG runtime operation.
    return active && !previousSignal;
}

inline bool ShouldPrimeStartupWindowOffExtensionLatch(bool effectiveActive, bool freshActivationEdge) {
    // The OFF-extension latch is intentionally one-shot per startup churn burst.
    // Prime it on a fresh activation edge (or a fresh authoritative handoff via
    // the dedicated caller path), but do not re-prime it on every later steady
    // active GetState/SetOptions poll or the startup window can keep extending
    // indefinitely during post-FSR OFF churn.
    return effectiveActive && freshActivationEdge;
}

inline CombinedRuntimeSignalUpdate ResolveCombinedRuntimeSignalUpdate(bool requestedActive, bool deferOffSignal,
                                                                      bool previousSignal, int requestedMultiplier) {
    CombinedRuntimeSignalUpdate update;
    update.deferredOffDuringStartupWindow = !requestedActive && deferOffSignal;
    update.effectiveActive = update.deferredOffDuringStartupWindow ? previousSignal : requestedActive;
    update.effectiveMultiplier = update.effectiveActive ? requestedMultiplier : 0;
    update.freshActivationEdge = requestedActive && !previousSignal;
    update.shouldExtendStartupTransitionWindow = update.deferredOffDuringStartupWindow && previousSignal;
    return update;
}

inline bool ShouldKeepOffChurnDeferredForStartupProtectedPostFSRComeback(
    bool startupTransitionWindowActive, bool hadFSRFGPhase, bool explicitSetOptionsActivationForCurrentComeback,
    bool safePostFSRBootstrapPath, bool startupActivationPending, bool postSLActiveButUnconfirmed,
    bool postSLConfirmedRendering, bool postSLConfirmedButStartupSettling,
    bool postSLConfirmedButRuntimeStateStabilizing) {
    if (startupTransitionWindowActive) {
        return true;
    }

    // A post-FSR comeback can still be half-armed after the literal startup window
    // has expired. Replaying the earlier OFF churn at that point can tear down the
    // same live comeback before PostSL has finished proving the recovered topology.
    // Explicit SetOptions(ON) is the strongest proof, but a GetState-only comeback
    // that already reached the repo's shared safe post-FSR bootstrap topology is
    // also far enough along that stale OFF churn must stay deferred until startup
    // protection really ends.
    const bool startupProtectedComebackProof =
        explicitSetOptionsActivationForCurrentComeback || safePostFSRBootstrapPath;
    const bool protectedPostSLWindow =
        postSLActiveButUnconfirmed || postSLConfirmedButStartupSettling || postSLConfirmedButRuntimeStateStabilizing;
    return hadFSRFGPhase && startupProtectedComebackProof && (startupActivationPending || protectedPostSLWindow) &&
           (!postSLConfirmedRendering || postSLConfirmedButStartupSettling ||
            postSLConfirmedButRuntimeStateStabilizing);
}

inline bool ShouldKeepOffChurnDeferredForStartupProtectedPureDLSSComeback(
    bool startupTransitionWindowActive, bool hadFSRFGPhase, bool explicitSetOptionsActivationForCurrentComeback,
    bool startupActivationPending, bool postSLActiveButUnconfirmed, bool postSLConfirmedRendering,
    bool postSLConfirmedButStartupSettling, bool postSLConfirmedButRuntimeStateStabilizing) {
    if (startupTransitionWindowActive) {
        return true;
    }

    // The same stale OFF churn can also collapse a fresh pure-DLSS startup after
    // expiry-driven PostSL activation but before the first confirmed render. GTA's
    // latest trace proves the first frame after settling ends can still carry the
    // same stale OFF burst, so keep only the stale-OFF guard alive for a short
    // post-settling stabilization window too.
    const bool protectedPostSLWindow =
        postSLActiveButUnconfirmed || postSLConfirmedButStartupSettling || postSLConfirmedButRuntimeStateStabilizing;
    return !hadFSRFGPhase && explicitSetOptionsActivationForCurrentComeback &&
           (startupActivationPending || protectedPostSLWindow) &&
           (!postSLConfirmedRendering || postSLConfirmedButStartupSettling ||
            postSLConfirmedButRuntimeStateStabilizing);
}

inline bool ShouldKeepOffChurnDeferredForStartupProtectedStreamlineComeback(
    bool startupTransitionWindowActive, bool hadFSRFGPhase, bool explicitSetOptionsActivationForCurrentComeback,
    bool safePostFSRBootstrapPath, bool startupActivationPending, bool postSLActiveButUnconfirmed,
    bool postSLConfirmedRendering, bool postSLConfirmedButStartupSettling,
    bool postSLConfirmedButRuntimeStateStabilizing) {
    return ShouldKeepOffChurnDeferredForStartupProtectedPostFSRComeback(
               startupTransitionWindowActive, hadFSRFGPhase, explicitSetOptionsActivationForCurrentComeback,
               safePostFSRBootstrapPath, startupActivationPending, postSLActiveButUnconfirmed, postSLConfirmedRendering,
               postSLConfirmedButStartupSettling, postSLConfirmedButRuntimeStateStabilizing) ||
           ShouldKeepOffChurnDeferredForStartupProtectedPureDLSSComeback(
               startupTransitionWindowActive, hadFSRFGPhase, explicitSetOptionsActivationForCurrentComeback,
               startupActivationPending, postSLActiveButUnconfirmed, postSLConfirmedRendering,
               postSLConfirmedButStartupSettling, postSLConfirmedButRuntimeStateStabilizing);
}

// A startup-protected SetOptions(OFF) is held until the comeback has settled (confirmed, past settling
// and stabilization, active proof reached - the state in which CE accepts a fresh title OFF as
// authoritative). What happens to it then depends on what the title said since:
//   - It reported its options as ON again, through slDLSSGSetOptions(ON) or through the options it
//     passes into slDLSSGGetState (a title's current intent, polled every frame by e.g. GTA V): the
//     held OFF was startup churn and is cleared. GTA session 20260421_213224 was such a case - the user
//     had just enabled DLSS-G, GTA kept polling with ON options, and forwarding the OFF would have kept
//     DLSS-G from ever coming up.
//   - It said nothing contrary: the held OFF is the title's latest request and reaches Streamline. It
//     used to be dropped once DLSS-G ran stably, which lost genuine OFFs: Witcher 3 through the 2.x bridge
//     (SetOptions on edges only, no GetState) opening its menu within the startup window kept DLSS-G on.
inline bool ShouldTitleOptionsSupersedeHeldOff(bool heldOff, bool getStateSucceeded, bool optionsProvided,
                                               bool optionsModeEnabled) {
    return heldOff && getStateSucceeded && optionsProvided && optionsModeEnabled;
}

// Where a held OFF is replayed: a title that marks its frames (PCL present-start on its own thread) gets
// it replayed there at its next marker, through CE's own SetOptions handling and outside every
// Streamline call. A Present detour can run on DLSS-G's presenter thread, where SetOptions is unsafe. A
// title that has not marked a frame since the hold keeps the Present-path forward.
inline bool ShouldReplayHeldOffOnTitleThread(bool heldOff, uint64_t titleFrameMarkerSequence,
                                             uint64_t titleFrameMarkerSequenceAtHold) {
    return heldOff && titleFrameMarkerSequence != titleFrameMarkerSequenceAtHold;
}

inline constexpr uint32_t GetStartupProtectedOffChurnActiveProofUpdateThreshold() {
    return 3;
}

inline bool HasStartupProtectedOffChurnActiveProof(uint32_t consecutiveActiveRuntimeUpdatesAfterOffChurn) {
    return consecutiveActiveRuntimeUpdatesAfterOffChurn >= GetStartupProtectedOffChurnActiveProofUpdateThreshold();
}

// Active proof after startup-protected OFF churn runs on two clocks: Streamline runtime updates that
// report FG active (GetState / SetOptions(ON)), and title frames presented while Streamline FG runs
// and PostSL renders (one PCL present-start marker per frame, which DLSS-G requires every frame).
// A title that polls GetState every frame advances both at the same pace, so its protection is
// unchanged. A title that calls SetOptions only on ON/OFF edges produced one active update per
// comeback and never reached the threshold: one suppressed OFF then kept every later genuine OFF
// suppressed for the rest of the session (Witcher 3 through the 2.x bridge, session
// 20261002_051703: DLSS-G stayed on in the game menu from the third FG-on onwards).
inline uint32_t GetStartupProtectedOffChurnActiveProof(uint32_t activeRuntimeUpdatesAfterOffChurn,
                                                       uint32_t activeTitleFramesAfterOffChurn) {
    return activeRuntimeUpdatesAfterOffChurn > activeTitleFramesAfterOffChurn ? activeRuntimeUpdatesAfterOffChurn
                                                                              : activeTitleFramesAfterOffChurn;
}

// A title frame counts once (a re-marked present reuses its frame token) and only while it is
// actually generated through: Streamline FG running and PostSL confirmed on the current epoch.
inline bool ShouldCountTitleFrameAsStartupProtectedActiveProof(bool offChurnProofPending, bool newTitleFrame,
                                                               bool streamlineFGRunning,
                                                               bool postSLConfirmedRendering) {
    return offChurnProofPending && newTitleFrame && streamlineFGRunning && postSLConfirmedRendering;
}

inline bool ShouldKeepStartupProtectedOffChurnDeferredUntilActiveProof(
    bool startupProtectedOffChurnObserved, uint32_t consecutiveActiveRuntimeUpdatesAfterOffChurn,
    bool startupProtectedComebackProof, bool postSLConfirmedRendering, bool postSLConfirmedButStartupSettling) {
    // PostSL overlay submission proves CE can render through the recovered route,
    // but GTA can keep delivering stale Streamline OFF state after that render
    // path is already confirmed. Once startup-protected OFF churn has been seen,
    // require a few real active Streamline runtime updates after the last OFF
    // before accepting an inactive edge as a genuine disable.
    return startupProtectedOffChurnObserved &&
           !HasStartupProtectedOffChurnActiveProof(consecutiveActiveRuntimeUpdatesAfterOffChurn) &&
           startupProtectedComebackProof && postSLConfirmedRendering && !postSLConfirmedButStartupSettling;
}

inline bool ShouldAcceptOffSignalDuringActivatedUnconfirmedStreamlineResume(
    bool requestedInactive, bool startupTransitionWindowActive, bool startupProtectedComebackProof,
    bool startupActivationPending, bool postSLActiveButUnconfirmed, bool postSLStartupActivationEntered,
    bool postSLConfirmedRendering, bool postSLConfirmedButStartupSettling,
    bool postSLConfirmedButRuntimeStateStabilizing) {
    // A Streamline OFF edge that arrives after retained PostSL activation has
    // entered but before the first confirmed render is no longer the early stale
    // startup churn this guard was designed to swallow. In GTA this is the
    // settings-menu suspend edge; deferring it keeps SL half-active and can stall
    // the runtime. Only accept it once the literal startup window is gone, and
    // only for a proven comeback that is still unconfirmed.
    return requestedInactive && !startupTransitionWindowActive && startupProtectedComebackProof &&
           (startupActivationPending || postSLActiveButUnconfirmed) && postSLActiveButUnconfirmed &&
           postSLStartupActivationEntered && !postSLConfirmedRendering && !postSLConfirmedButStartupSettling &&
           !postSLConfirmedButRuntimeStateStabilizing;
}

inline bool ShouldTreatExplicitSetOptionsDisableAsAuthoritative(
    bool requestedInactive, bool sourceWasSetOptions, bool postSLConfirmedRendering, bool startupActivationPending,
    bool postSLActiveButUnconfirmed, bool postSLConfirmedButStartupSettling,
    bool postSLConfirmedButRuntimeStateStabilizing, bool acceptedRuntimeOffAwaitingSetOptions = false) {
    // Once PostSL has actually rendered through the current topology and no
    // startup/proof window is still settling, an explicit slDLSSGSetOptions(OFF)
    // is the app's real FG mode switch. Keep the early stale-OFF guard for
    // unconfirmed or still-stabilizing paths, but do not let it make the public
    // overlay state say DLSS FG after the app has intentionally disabled it.
    // GetState can expose the real user-requested OFF edge before the matching
    // SetOptions call reaches this hook. Once that edge has been accepted, the
    // matching SetOptions(OFF) must reach Streamline even if stale startup flags
    // are still unwinding; otherwise CE reports OFF while leaving the runtime's
    // old FG queue alive.
    return requestedInactive && sourceWasSetOptions &&
           (acceptedRuntimeOffAwaitingSetOptions ||
            (postSLConfirmedRendering && !startupActivationPending && !postSLActiveButUnconfirmed &&
             !postSLConfirmedButStartupSettling && !postSLConfirmedButRuntimeStateStabilizing));
}

inline bool ShouldLatchAcceptedRuntimeOffAwaitingSetOptions(bool previousRuntimeActive, bool effectiveRuntimeActive,
                                                            bool sourceWasGetState) {
    return previousRuntimeActive && !effectiveRuntimeActive && sourceWasGetState;
}

inline bool ResolveCurrentComebackExplicitSetOptionsActivation(bool previousExplicitSetOptionsActivation,
                                                               bool effectiveSignalActive, bool freshActivationEdge,
                                                               bool explicitSetOptionsEnableSignal) {
    if (freshActivationEdge) {
        return explicitSetOptionsEnableSignal;
    }

    if (!effectiveSignalActive) {
        return false;
    }

    // Some runtimes surface the live comeback as active via GetState first and
    // only then deliver the explicit SetOptions(ON) for that same already-live
    // comeback. Preserve the stronger explicit provenance once that real enable
    // request arrives instead of leaving the comeback permanently classified as
    // GetState-only just because the shared active signal was already ON.
    if (explicitSetOptionsEnableSignal) {
        return true;
    }

    // Startup-window OFF churn can temporarily re-arm provisional GetState
    // suppression without changing the provenance of the current comeback.
    return previousExplicitSetOptionsActivation;
}

inline bool IsLiveFSRRuntimeHandoffSource(bool currentlyAuthoritativeFSRActive, bool currentRuntimeModeIsFSRFG) {
    return currentlyAuthoritativeFSRActive || currentRuntimeModeIsFSRFG;
}

inline bool ShouldPrepareForStreamlineEnableBeforeOriginalCall(bool requestedEnabled,
                                                               bool currentlyAuthoritativeFSRActive,
                                                               bool currentRuntimeModeIsFSRFG,
                                                               bool runtimeOwnsSwapchain) {
    return requestedEnabled && runtimeOwnsSwapchain &&
           IsLiveFSRRuntimeHandoffSource(currentlyAuthoritativeFSRActive, currentRuntimeModeIsFSRFG);
}

inline bool ShouldRequestStreamlineEnablePreparationOnReflexActivation(bool reflexActivating,
                                                                       bool currentlyAuthoritativeFSRActive,
                                                                       bool currentRuntimeModeIsFSRFG,
                                                                       bool runtimeOwnsSwapchain) {
    return reflexActivating && runtimeOwnsSwapchain &&
           IsLiveFSRRuntimeHandoffSource(currentlyAuthoritativeFSRActive, currentRuntimeModeIsFSRFG);
}

inline bool ShouldSuppressSetOptionsOffDuringStartupTransitionWindow(bool requestedDisabled,
                                                                     bool startupTransitionWindowActive) {
    return requestedDisabled && startupTransitionWindowActive;
}

inline bool ShouldTriggerDirectPostSLCallbackAfterStartupWindowExpiry(bool activationPending,
                                                                      bool postSLStartupActivationEntered) {
    return activationPending && !postSLStartupActivationEntered;
}

inline ObserverOnlyHeuristicCleanup ResolveObserverOnlyHeuristicCleanupForStreamlineSignalTransition(bool active) {
    ObserverOnlyHeuristicCleanup cleanup;
    cleanup.clearRecentTeardownGrace = active;
    cleanup.seedRecentTeardownGrace = !active;
    cleanup.resetQueueChangeHeuristic = true;
    cleanup.clearHeuristicFSR = true;
    cleanup.clearNvidiaSmoothMotion = true;
    return cleanup;
}

inline bool ShouldKeepPureObserverOnlyStreamlineBehavior(bool observerOnlyEnabled, bool observerPolicyOnlyEnabled) {
    return observerOnlyEnabled && !observerPolicyOnlyEnabled;
}

inline bool ShouldPreserveObserverPolicyOnlyStartupTransitionWindow(bool observerOnlyEnabled,
                                                                    bool observerPolicyOnlyEnabled) {
    return observerOnlyEnabled && observerPolicyOnlyEnabled;
}

}  // namespace ce::streamline_runtime_policy
