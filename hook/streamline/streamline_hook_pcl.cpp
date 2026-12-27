#include "streamline_hook_internal.h"
#include "streamline_interposer_takeover.h"

#include "common/logging/log_privacy.h"

#include "hook/metrics/perf_logger.h"
#include "hook/metrics/streamline_pcl_latency.h"
#include "hook/metrics/system_latency_frame_begin.h"
#include "hook/fg/fg_detection.h"
#include "hook/fg/fg_transition_trace.h"

#include <sl_pcl.h>

namespace {

using PclSetMarkerFn = PFun_slPCLSetMarker*;

// The title's marker call has two names with one signature and the same marker values. Up to Streamline 2.2 it is the
// Reflex feature's slReflexSetMarker and there is no PCL feature; later it is the PCL feature's slPCLSetMarker. A runtime
// may serve both and pass one on to the other, so each has its own hook and the outer call of a thread counts.
struct TitleMarkerHook {
    const char* name;
    PclSetMarkerFn original = nullptr;
    std::atomic<void*> target{nullptr};
    std::atomic<void*> importFallbackAttemptedTarget{nullptr};
    std::atomic<void*> failedTarget{nullptr};
    std::atomic<uint32_t> failedAttempts{0};
    std::atomic<bool> hooked{false};
    std::atomic<bool> lookupLogged{false};
    std::atomic<bool> returnedWrapperLogged{false};
    std::atomic<bool> proactiveGapLogged{false};
};

std::mutex g_pclHookMutex;
TitleMarkerHook g_pclMarkerHook{"slPCLSetMarker"};
TitleMarkerHook g_reflexMarkerHook{"slReflexSetMarker"};
thread_local bool t_titleMarkerCallActive = false;
std::atomic<bool> g_pclReportLogged{false};
ce::system_latency::PclMarkerHistory g_pclMarkerHistory;

void RegisterPclReportProvider() {
    ce::system_latency::SetSupplementalNativeReportProvider(StreamlineHook::QueryPCLLatencyReport);
}

PclSetMarkerFn GetCallableOriginalSetMarker(const TitleMarkerHook& hook) {
    PclSetMarkerFn original = hook.original;
    return IsSavedStreamlineOriginalCallable(hook.name, reinterpret_cast<void*>(original),
                                             hook.target.load(std::memory_order_acquire), "marker feature module")
               ? original
               : nullptr;
}

template <TitleMarkerHook& kHook>
sl::Result Hooked_slPCLSetMarker(sl::PCLMarker marker, const sl::FrameToken& frame) {
    PclSetMarkerFn original = GetCallableOriginalSetMarker(kHook);
    if (!original)
        return static_cast<sl::Result>(streamline_hook_kSlResultErrorInvalidState);
    if (HookIsShuttingDown() || t_titleMarkerCallActive)
        return original(marker, frame);

    const uint32_t markerValue = static_cast<uint32_t>(marker);
    const bool captureMarker = markerValue == ce::system_latency::PclMarkerHistory::kSimulationStartMarker ||
                               markerValue == ce::system_latency::PclMarkerHistory::kPresentStartMarker;
    const int64_t markerTimeUs = captureMarker ? PerfLogger::GetQpcUs() : 0;
    const uint64_t frameId = captureMarker ? static_cast<uint32_t>(frame) : 0;

    t_titleMarkerCallActive = true;
    const sl::Result result = original(marker, frame);
    t_titleMarkerCallActive = false;
    if (result == sl::Result::eOk && captureMarker) {
        int64_t simulationStartUs = 0;
        if (g_pclMarkerHistory.Record(markerValue, frameId, markerTimeUs, &simulationStartUs) &&
            simulationStartUs > 0) {
            // Frame-ID-exact input anchor for the estimate path, including
            // under FSR FG where the report itself is not consumed.
            ce::system_latency::NoteMarkerFrameBegin(simulationStartUs, markerTimeUs, GetCurrentThreadId());
        }
        // The title's per-frame clock: proof for the startup-protected OFF churn (titles that never
        // poll GetState report "still active" through nothing else), and the point on the title's
        // own thread, outside every Streamline call, where a held OFF is replayed.
        if (markerValue == ce::system_latency::PclMarkerHistory::kPresentStartMarker &&
            !StreamlineHook::CeIssuedFrameMarkerScope::Active() && !StreamlineHook::IsExternalOverlayPresentGuardActive()) {
            ce::fg_session::RecordStreamlineStartupTitlePresent(static_cast<uint32_t>(frameId), markerTimeUs);
            streamline_hook_g_TitleFrameMarkerSequence.fetch_add(1, std::memory_order_acq_rel);
            NoteStartupProtectedActiveTitleFrame(frameId);
            StreamlineHook::ServiceHeldSetOptionsOffOnTitleFrame();
            // The application frame boundary on every DLSS-G route, also where the game's Present into
            // Streamline never reaches CE's DXGI hook (output_ratio_window.h).
            if (DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire))
                g_FGCompat.NoteApplicationFrame(ce::fg_runtime::ApplicationFrameSource::kTitleMarker);
        }
    } else if (result != sl::Result::eOk && captureMarker) {
        static std::atomic<uint32_t> s_forwardFailureCount{0};
        const uint32_t failureCount = s_forwardFailureCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ce::log_meter::ShouldLogCadence(failureCount, 5, 300)) {
            HookLogImportant("Streamline Hook: %s forward failed (marker=%u frame=%llu result=%d count=%u)",
                             kHook.name, markerValue, static_cast<unsigned long long>(frameId), static_cast<int>(result),
                             failureCount);
        }
    }
    return result;
}

}  // namespace

namespace {

bool MaybeHookTitleMarker(TitleMarkerHook& hook, void* detour, void*& function, bool fallbackToReturnedWrapper) {
    if (!function)
        return false;

    if (function == detour) {
        hook.hooked.store(true, std::memory_order_release);
        RegisterPclReportProvider();
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(g_pclHookMutex);
        if (!hook.hooked.load(std::memory_order_acquire) || hook.target.load(std::memory_order_acquire) != function) {
            const void* previousTarget = hook.target.load(std::memory_order_acquire);
            InstallInlineHookOnce(function, detour, hook.original, hook.hooked, hook.target, hook.name,
                                  &hook.failedTarget, &hook.failedAttempts);
            if (!hook.hooked.load(std::memory_order_acquire)) {
                TryInstallFeatureImportFallbackForOwningModule(
                    function, hook.name, detour, reinterpret_cast<void**>(&hook.original),
                    hook.importFallbackAttemptedTarget, hook.name);
            }
            if (hook.hooked.load(std::memory_order_acquire) &&
                hook.target.load(std::memory_order_acquire) == function && previousTarget != function) {
                g_pclMarkerHistory.Reset();
                g_pclReportLogged.store(false, std::memory_order_release);
            }
        }
    }

    const bool hookReady = hook.hooked.load(std::memory_order_acquire);
    if (hookReady)
        RegisterPclReportProvider();
    if (fallbackToReturnedWrapper && !hookReady) {
        if (!hook.original)
            hook.original = reinterpret_cast<PclSetMarkerFn>(function);
        LogReturnedWrapperFallbackOnce(hook.returnedWrapperLogged, hook.name, function, detour, hookReady);
        function = detour;
        RegisterPclReportProvider();
        return true;
    }
    return hookReady;
}

bool InvalidateTitleMarkerHookForModule(TitleMarkerHook& hook, const void* moduleBase, size_t moduleSizeBytes,
                                        const char* moduleBaseName) {
    if (ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(
            hook.failedTarget.load(std::memory_order_acquire), nullptr, moduleBase, moduleSizeBytes)) {
        hook.failedTarget.store(nullptr, std::memory_order_release);
        hook.failedAttempts.store(0, std::memory_order_release);
    }
    void* target = hook.target.load(std::memory_order_acquire);
    void* original = reinterpret_cast<void*>(hook.original);
    if (!ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(target, original, moduleBase,
                                                                                      moduleSizeBytes)) {
        return false;
    }

    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&hook.original), nullptr);
    hook.target.store(nullptr, std::memory_order_release);
    hook.importFallbackAttemptedTarget.store(nullptr, std::memory_order_release);
    hook.failedTarget.store(nullptr, std::memory_order_release);
    hook.failedAttempts.store(0, std::memory_order_release);
    streamline_hook_g_PCLUnavailableQueries.store(0, std::memory_order_release);
    hook.hooked.store(false, std::memory_order_release);
    hook.lookupLogged.store(false, std::memory_order_release);
    hook.returnedWrapperLogged.store(false, std::memory_order_release);
    hook.proactiveGapLogged.store(false, std::memory_order_release);
    HookLogImportant("Streamline Hook: Invalidated %s hook slot for unloaded %s "
                     "(target=%p original=%p base=%p size=0x%zX)",
                     hook.name, moduleBaseName ? moduleBaseName : "Streamline module", target, original, moduleBase,
                     moduleSizeBytes);
    return true;
}

}  // namespace

bool MaybeHookPCLSetMarker(void*& function, bool fallbackToReturnedWrapper) {
    return MaybeHookTitleMarker(g_pclMarkerHook, reinterpret_cast<void*>(&Hooked_slPCLSetMarker<g_pclMarkerHook>),
                                function, fallbackToReturnedWrapper);
}

bool MaybeHookReflexSetMarker(void*& function, bool fallbackToReturnedWrapper) {
    return MaybeHookTitleMarker(g_reflexMarkerHook,
                                reinterpret_cast<void*>(&Hooked_slPCLSetMarker<g_reflexMarkerHook>), function,
                                fallbackToReturnedWrapper);
}

bool TryResolveReflexSetMarkerHook() {
    if (g_reflexMarkerHook.hooked.load(std::memory_order_acquire))
        return true;
    auto getFeature = GetCallableOriginalGetFeatureFunction();
    if (!getFeature)
        return false;
    void* function = nullptr;
    const uint64_t generation = streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
    const slResult result = getFeature(streamline_hook_kSLFeatureReflex, g_reflexMarkerHook.name, function);
    if (result != streamline_hook_kSlResultOk || !function ||
        streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) != generation ||
        !DoesAddressBelongToLoadedModule(function, nullptr, nullptr, 0, nullptr)) {
        return false;
    }
    const bool ready = MaybeHookReflexSetMarker(function, false);
    if (!ready)
        LogProactiveFeatureHookGapOnce(g_reflexMarkerHook.proactiveGapLogged, g_reflexMarkerHook.name, function);
    return ready;
}

bool IsPCLSetMarkerHookReady() {
    return g_pclMarkerHook.hooked.load(std::memory_order_acquire);
}

bool IsPCLSetMarkerHookComplete() {
    const bool pclEligible = ce::streamline_runtime_policy::IsPclFeatureQueryEligible(
        GetModuleHandleA("sl.pcl.dll") != nullptr, GetModuleHandleA("sl.reflex.dll") != nullptr,
        streamline_hook_g_ReflexSleepHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_ReflexSetOptionsHooked.load(std::memory_order_acquire) ||
            streamline_hook_g_ReflexSetConstantsHooked.load(std::memory_order_acquire));
    return ce::streamline_runtime_policy::IsPclFeatureResolutionComplete(
        pclEligible, IsPCLSetMarkerHookReady(), g_pclMarkerHook.failedAttempts.load(std::memory_order_acquire),
        streamline_hook_g_PCLUnavailableQueries.load(std::memory_order_acquire));
}

void LogPCLFeatureLookupOutcome(void* originalTarget, void* returnedTarget, bool hookReady) {
    LogFeatureLookupOutcomeOnce(g_pclMarkerHook.lookupLogged, g_pclMarkerHook.name, originalTarget, returnedTarget,
                                hookReady);
}

void LogReflexMarkerLookupOutcome(void* originalTarget, void* returnedTarget, bool hookReady) {
    LogFeatureLookupOutcomeOnce(g_reflexMarkerHook.lookupLogged, g_reflexMarkerHook.name, originalTarget,
                                returnedTarget, hookReady);
}

void LogPCLProactiveFeatureHookGap(void* target) {
    LogProactiveFeatureHookGapOnce(g_pclMarkerHook.proactiveGapLogged, g_pclMarkerHook.name, target);
}

void LogPCLFeatureResolutionAttempt(const char* interposerSource, const void* interposerModule, int result,
                                    void* markerFunction, bool teardownObserved, bool inLoadedModule,
                                    const char* ownerPath, int unavailableQueries, bool hooked) {
    static ce::log_meter::StreamChangeGate<4> s_attemptGate;
    const uint64_t streamKey = ce::log_meter::FieldKey(interposerSource ? interposerSource : "unknown", interposerModule);
    const uint64_t stateKey = ce::log_meter::FieldKey(
        result, markerFunction != nullptr, teardownObserved, inLoadedModule, hooked,
        unavailableQueries >= ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit);
    const auto verdict = s_attemptGate.Observe(streamKey, stateKey);
    if (!verdict)
        return;
    const std::string displayOwner =
        (ownerPath && ownerPath[0]) ? ce::privacy::CollapsePathForLog(ownerPath) : std::string("none");
    HookLogImportant(
        "Streamline Hook: slPCLSetMarker query via %s (%p) result=%d ptr=%p teardown=%d inLoadedModule=%d "
        "owner=%s hooked=%d unavailable=%d/%d%s",
        interposerSource ? interposerSource : "unknown", interposerModule, result, markerFunction,
        teardownObserved ? 1 : 0, inLoadedModule ? 1 : 0, displayOwner.c_str(),
        hooked ? 1 : 0, unavailableQueries, ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit,
        ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

ce::streamline_runtime_policy::CoResidentPclResult TryResolvePCLViaCoResidentInterposers(
    const void* primaryInterposer, const void* const* pinnedModules, size_t pinnedCount) {
    return ce::streamline_runtime_policy::TryResolveCoResidentPclModules(
        pinnedModules, pinnedCount,
        [&](const void* modulePtr) -> void* {
            auto mod = reinterpret_cast<HMODULE>(const_cast<void*>(modulePtr));
            if (!mod || mod == primaryInterposer ||
                ce::streamline_interposer_takeover::IsSupersededInterposerModule(mod))
                return nullptr;
            char path[MAX_PATH] = {};
            if (!GetModuleFileNameA(mod, path, static_cast<DWORD>(sizeof(path))))
                return nullptr;
            const char* baseName = GetModuleBaseName(path);
            if (!baseName || _stricmp(baseName, "sl.interposer.dll") != 0)
                return nullptr;
            auto getFeature = reinterpret_cast<::PFN_slGetFeatureFunction>(GetProcAddress(mod, "slGetFeatureFunction"));
            if (!getFeature)
                return nullptr;
            void* markerFunction = nullptr;
            const uint64_t queryGenerationBefore =
                streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire);
            const slResult result = getFeature(streamline_hook_kSLFeaturePCL, "slPCLSetMarker", markerFunction);
            const bool teardownObserved =
                streamline_hook_g_StreamlineModuleUnloadGeneration.load(std::memory_order_acquire) !=
                queryGenerationBefore;
            char ownerPath[MAX_PATH] = {};
            const bool inLoadedModule =
                markerFunction && !teardownObserved &&
                DoesAddressBelongToLoadedModule(markerFunction, nullptr, ownerPath,
                                                static_cast<DWORD>(sizeof(ownerPath)), nullptr);
            if (result == streamline_hook_kSlResultOk && markerFunction && !teardownObserved && inLoadedModule) {
                return markerFunction;
            }
            LogPCLFeatureResolutionAttempt(
                "co-resident", mod, result, markerFunction, teardownObserved, inLoadedModule, ownerPath,
                streamline_hook_g_PCLUnavailableQueries.load(std::memory_order_acquire), false);
            return nullptr;
        },
        [&](const void* modulePtr, void* markerFunction) -> bool {
            auto mod = reinterpret_cast<HMODULE>(const_cast<void*>(modulePtr));
            char ownerPath[MAX_PATH] = {};
            DoesAddressBelongToLoadedModule(markerFunction, nullptr, ownerPath,
                                            static_cast<DWORD>(sizeof(ownerPath)), nullptr);
            const bool hooked = MaybeHookPCLSetMarker(markerFunction, false);
            const bool ready = hooked || IsPCLSetMarkerHookReady();
            if (ready) {
                streamline_hook_g_PCLUnavailableQueries.store(0, std::memory_order_release);
            }
            LogPCLFeatureResolutionAttempt(
                "co-resident", mod, streamline_hook_kSlResultOk, markerFunction, false, true, ownerPath,
                ready ? 0 : streamline_hook_g_PCLUnavailableQueries.load(std::memory_order_acquire), ready);
            if (!ready) {
                LogPCLProactiveFeatureHookGap(markerFunction);
            }
            return ready;
        });
}

int InvalidateMarkerHooksForModule(const void* moduleBase, size_t moduleSizeBytes, const char* moduleBaseName) {
    int invalidated = 0;
    for (TitleMarkerHook* hook : {&g_pclMarkerHook, &g_reflexMarkerHook})
        invalidated += InvalidateTitleMarkerHookForModule(*hook, moduleBase, moduleSizeBytes, moduleBaseName) ? 1 : 0;
    return invalidated;
}

void ResetPCLLatencyCapture() {
    g_pclMarkerHistory.Reset();
    g_pclReportLogged.store(false, std::memory_order_release);
}

namespace StreamlineHook {

bool QueryPCLLatencyReport(ce::system_latency::NativeReport& report) {
    if (g_FGCompat.IsFSRFGApiActive() ||
        ce::fg_runtime::RuntimeModeUsesFSR(g_FGCompat.GetRuntimeMode())) {
        ResetPCLLatencyCapture();
        return false;
    }
    if (!g_pclMarkerHistory.BuildFreshReport(report, PerfLogger::GetQpcUs()))
        return false;
    if (!g_pclReportLogged.exchange(true, std::memory_order_acq_rel)) {
        HookLogImportant("Streamline Hook: PCL marker latency report available (frames=%zu pcl=%d reflex=%d)",
                         report.count, g_pclMarkerHook.hooked.load(std::memory_order_acquire) ? 1 : 0,
                         g_reflexMarkerHook.hooked.load(std::memory_order_acquire) ? 1 : 0);
    }
    return true;
}

}  // namespace StreamlineHook
