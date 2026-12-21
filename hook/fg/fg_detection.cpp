#include "fg_detection.h"
#include "hook/runtime/hook_clock.h"
#include <cmath>
#include <cstring>
#include "common/logging/log_meter.h"
#include "hook/runtime/hook_common.h"

// Use HookLog from hook_common - forward declared in header
// If not available, define a stub
#ifndef HOOKLOG_DEFINED
extern void HookLog(const char* fmt, ...);
#endif

// Forward declaration for swapchain invalidation when FG type changes
// Only available in DX12 builds, not Vulkan layer
#ifndef VK_LAYER_CE_OVERLAY
extern void DX12_InvalidateSwapchain();
extern void SetSwapchainWrapperDisabled(bool disabled);
#define HAS_DX12_INVALIDATE 1
#else
#define HAS_DX12_INVALIDATE 0
static void DX12_InvalidateSwapchain() {}  // Stub for Vulkan layer
static void SetSwapchainWrapperDisabled(bool disabled) {}
#endif

FGCompatibility g_FGCompat;

namespace {

FGCompatibility::FGType RuntimeModeToFGType(ce::fg_runtime::RuntimeMode mode, int dlssMultiplier) {
    switch (mode) {
        case ce::fg_runtime::RuntimeMode::kDLSSFG:
            return dlssMultiplier >= 3 ? FGCompatibility::FGType::DLSS_MSFG : FGCompatibility::FGType::DLSS_FG;
        case ce::fg_runtime::RuntimeMode::kFSRFG:
            return FGCompatibility::FGType::FSR_FG;
        case ce::fg_runtime::RuntimeMode::kNvidiaSmoothMotion:
            return FGCompatibility::FGType::NVIDIA_SM;
        case ce::fg_runtime::RuntimeMode::kXeFG:
            return FGCompatibility::FGType::XeFG;
        case ce::fg_runtime::RuntimeMode::kUnknown:
            return FGCompatibility::FGType::Unknown;
        case ce::fg_runtime::RuntimeMode::kOff:
        case ce::fg_runtime::RuntimeMode::kStreamlineNoFG:
        default:
            return FGCompatibility::FGType::None;
    }
}

// dlssFGMultiplierState: an evaluation was seen since DLSS FG turned on.
constexpr uint32_t kDLSSFactorEvaluated = 1u << 16;

}  // namespace

int64_t FGCompatibility::GetCurrentTimeUs() const {
    static int64_t qpcFreq = 0;
    if (qpcFreq == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        qpcFreq = f.QuadPart;
    }
    LARGE_INTEGER qpc;
    ce::hook_clock::QueryCounter(&qpc);
    return (qpc.QuadPart * 1000000) / qpcFreq;
}

const char* FGCompatibility::GetFGTypeName(FGType type) const {
    switch (type) {
        case FGType::None:
            return "None";
        case FGType::DLSS_FG:
            return "DLSS_FG";
        case FGType::FSR_FG:
            return "FSR_FG";
        case FGType::DLSS_MSFG:
            return "DLSS_MSFG";
        case FGType::NVIDIA_SM:
            return "NVIDIA_SM";
        case FGType::XeFG:
            return "XeFG";
        case FGType::Unknown:
            return "Unknown";
        default:
            return "Invalid";
    }
}

ce::fg_runtime::DetectionSnapshot FGCompatibility::CaptureDetectionSnapshot() const {
    ce::fg_runtime::DetectionSnapshot snapshot;
    snapshot.dormant = dormantMode.load(std::memory_order_acquire);
    snapshot.nvPresentLoaded = nvPresentDetected.load(std::memory_order_acquire);
    snapshot.streamlineLoaded = streamlineSupportPresent.load(std::memory_order_acquire);
    snapshot.streamlineFGSignaled = streamlineFGSignal.load(std::memory_order_acquire);
    snapshot.dlssFGApiActive = dlssFGApiActive.load(std::memory_order_acquire);
    snapshot.fsrFGApiActive = fsrFGApiActive.load(std::memory_order_acquire);
    snapshot.heuristicFSRFGActive = heuristicFSRFGActive.load(std::memory_order_acquire);
    snapshot.nvidiaSmoothMotionDetected = nvidiaSmoothMotionDetected.load(std::memory_order_acquire);
    snapshot.dlssFGMultiplier = GetDLSSFGMultiplier();
    snapshot.xefgPresenterActive = xefgPresenterActive.load(std::memory_order_acquire);
    snapshot.xefgEnabled = xefgEnabled.load(std::memory_order_acquire);
    snapshot.xefgMeasuredNotGenerating = xefgMeasuredNotGenerating.load(std::memory_order_acquire);
    return snapshot;
}

ce::fg_runtime::RuntimeMode FGCompatibility::GetRuntimeMode() const {
    return ce::fg_runtime::ClassifyRuntimeMode(CaptureDetectionSnapshot());
}

FGCompatibility::FGType FGCompatibility::GetActiveFGType() const {
    return RuntimeModeToFGType(GetRuntimeMode(), GetDLSSFGMultiplier());
}

bool FGCompatibility::IsFGActive() const {
    return ce::fg_runtime::IsRuntimeFGActive(GetRuntimeMode());
}

void FGCompatibility::SetDLSSFGActive(bool active, int multiplier, DLSSFactorSource source) {
    std::lock_guard transitionLock(fgApiTransitionLock);
    UpdateDLSSFGActive(active, multiplier, source);
}

void FGCompatibility::UpdateDLSSFGActive(bool active, int multiplier, DLSSFactorSource source) {
    if (active) {
        // If heuristic FSR FG is active BUT the Streamline hook has NOT
        // signaled FG, suppress — the SL API call might be spurious.
        // When streamlineFGSignal IS set, SL told us it's really running
        // FG, so trust that over the heuristic and clear the FSR flag.
        if (heuristicFSRFGActive.load(std::memory_order_acquire)) {
            if (!streamlineFGSignal.load(std::memory_order_acquire)) {
                HookLog("FG: Suppressing DLSS FG API activation — heuristic FSR FG is active, SL signal OFF");
                return;
            }

            // SL says FG is running AND heuristic says FSR FG — SL wins.
            heuristicFSRFGActive.store(false, std::memory_order_release);
            HookLog("FG: SL FG signal overrides heuristic FSR FG — clearing heuristic flag");
        }

        // Direct FFX confirmation is scoped to one authoritative FSR FG
        // activation.  Clear it before publishing FSR inactive so readers can
        // never reconstruct stale native-FSR Present ownership after DLSS wins.
        if (directFFXApiConfirmed.exchange(false, std::memory_order_acq_rel)) {
            HookLog("FG: Cleared direct FFX API confirmation — DLSS FG took priority");
        }

        if (fsrFGApiActive.load(std::memory_order_acquire)) {
            HookLog("FG: Clearing FSR FG API state — DLSS FG API takes priority");
            fsrFGApiActive.store(false, std::memory_order_release);
            fsrFGMultiplier.store(0, std::memory_order_release);
        }
    }

    if (!active) {
        dlssFGMultiplierState.store(0, std::memory_order_release);
    } else if (multiplier >= 2) {
        UpdateDLSSFGMultiplier(multiplier, source);
    }
    const bool wasActive = dlssFGApiActive.exchange(active, std::memory_order_acq_rel);
    PublishDLSSFGSharedState();
    if (wasActive != active) {
        // A new activation proves idleness afresh (IsDLSSGGenerationIdle).
        {
            std::lock_guard<std::mutex> lock(outputRatioLock);
            outputRatio.Reset();
            outputRatioSingle.store(false, std::memory_order_release);
        }
        dlssgHealthIdle.store(false, std::memory_order_release);
        HookLog("FG: DLSS FG API %s (dormant=%d)", active ? "ACTIVATED" : "DEACTIVATED", dormantMode.load() ? 1 : 0);

        // Enable metrics when FG is confirmed active
        if (active && dormantMode.load()) {
            dormantMode.store(false, std::memory_order_release);
            HookLog("FG: Disabled dormant mode for DLSS FG metrics");
        }

        HookLog("FG: Active type now %s", GetFGTypeName(GetActiveFGType()));
    }
}

void FGCompatibility::SetDLSSFGMultiplier(int multiplier) {
    std::lock_guard lock(fgApiTransitionLock);
    UpdateDLSSFGMultiplier(multiplier, DLSSFactorSource::kRequest);
    PublishDLSSFGSharedState();
}

void FGCompatibility::NoteDLSSFGRuntimeMultiplier(int multiplier) {
    std::lock_guard lock(fgApiTransitionLock);
    UpdateDLSSFGMultiplier(multiplier, DLSSFactorSource::kEvaluation);
    PublishDLSSFGSharedState();
}

bool FGCompatibility::NoteDLSSFGMeasuredMultiplier(int multiplier) {
    std::lock_guard lock(fgApiTransitionLock);
    const uint32_t normalized = static_cast<uint32_t>(NormalizeDLSSFGFactor(multiplier));
    const uint32_t state = dlssFGMultiplierState.load(std::memory_order_relaxed);
    if (normalized < 2 || (state & kDLSSFactorEvaluated) != 0 || !dlssFGApiActive.load(std::memory_order_acquire)) {
        return false;
    }
    StoreDLSSFGMultiplier(state & 0xffu, normalized, false, "measured");
    PublishDLSSFGSharedState();
    return true;
}

void FGCompatibility::PublishDLSSFGSharedState() {
#ifndef VK_LAYER_CE_OVERLAY
    if (auto* layout = g_IPC ? g_IPC->GetSharedMem() : nullptr) {
        layout->dlssState.PublishFGState(GetCurrentProcessId(), IsDLSSFGApiActive(), GetDLSSFGMultiplier());
    }
#endif
}

void FGCompatibility::UpdateDLSSFGMultiplier(int multiplier, DLSSFactorSource source) {
    const bool runtimeObservation = source != DLSSFactorSource::kRequest;
    const uint32_t normalized = static_cast<uint32_t>(NormalizeDLSSFGFactor(multiplier));
    // A request the game changed may be what the runtime does next, and the runtime's next evaluation says so either
    // way. A repeated one is the game's poll restating its option, which says nothing about the runtime: W3 asked for
    // 2x on the game thread at every poll while its evaluations ran 4x on the presenter thread (session
    // 20261106_195839: 3680 false factor flips in three minutes, every game frame still 4 outputs).
    const uint32_t previous = dlssFGMultiplierState.load(std::memory_order_relaxed);
    const uint32_t previousRequest = previous & 0xffu;
    const uint32_t previousEffective = (previous >> 8) & 0xffu;
    // Streamline reuses NGX parameter blocks across activations (session 20261221_140328).
    if (source == DLSSFactorSource::kCreation && previousEffective >= 2) {
        if (normalized >= 2 && normalized != previousEffective) {
            static ce::log_meter::ChangeGate s_ignoredCreation;
            if (const auto verdict = s_ignoredCreation.Observe(
                    ce::log_meter::FieldKey(previousEffective, normalized, (previous & kDLSSFactorEvaluated) != 0))) {
                HookLog("FG: Ignored DLSS FG creation multiplier %ux; keeping %s %ux%s", normalized,
                        (previous & kDLSSFactorEvaluated) != 0 ? "evaluated" : "known", previousEffective,
                        ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
            }
        }
        return;
    }
    const uint32_t request = runtimeObservation ? previousRequest : normalized;
    const uint32_t effective =
        runtimeObservation || normalized == 0 || previousRequest != normalized || previousEffective < 2
            ? normalized : previousEffective;
    const bool evaluated = effective != 0 && (source == DLSSFactorSource::kEvaluation ||
                                              (previous & kDLSSFactorEvaluated) != 0);
    StoreDLSSFGMultiplier(request, effective, evaluated,
                          source == DLSSFactorSource::kEvaluation ? "evaluation"
                          : source == DLSSFactorSource::kCreation ? "creation"
                                                                  : "request");
}

void FGCompatibility::StoreDLSSFGMultiplier(uint32_t request, uint32_t effective, bool evaluated, const char* origin) {
    const uint32_t previous = dlssFGMultiplierState.exchange(
        request | (effective << 8) | (evaluated ? kDLSSFactorEvaluated : 0u), std::memory_order_acq_rel);
    const int normalizedMultiplier = static_cast<int>(effective);
    const int previousMultiplier = static_cast<int>((previous >> 8) & 0xffu);
    if (previousMultiplier == normalizedMultiplier) {
        return;
    }

    // A real change is rare with a fixed factor and can be frequent under dynamic
    // multi-frame generation. Keep the first few - that is where an activation, or
    // a factor stuck at the wrong value, actually shows - then a heartbeat carrying
    // the observed range instead of every step.
    const uint32_t changeIndex = dlssFGMultiplierChanges.fetch_add(1, std::memory_order_relaxed) + 1;
    int observedLow = dlssFGMultiplierObservedLow.load(std::memory_order_relaxed);
    while (normalizedMultiplier > 0 && (observedLow == 0 || normalizedMultiplier < observedLow) &&
           !dlssFGMultiplierObservedLow.compare_exchange_weak(observedLow, normalizedMultiplier,
                                                              std::memory_order_relaxed)) {
    }
    int observedHigh = dlssFGMultiplierObservedHigh.load(std::memory_order_relaxed);
    while (normalizedMultiplier > observedHigh &&
           !dlssFGMultiplierObservedHigh.compare_exchange_weak(observedHigh, normalizedMultiplier,
                                                               std::memory_order_relaxed)) {
    }

    if (!ce::log_meter::ShouldLogCadence(changeIndex, kDLSSFGMultiplierLogBurst, kDLSSFGMultiplierLogStride)) {
        return;
    }
    HookLog("FG: DLSS FG multiplier %d -> %d (change %u, observed %dx..%dx, source=%s)", previousMultiplier,
            normalizedMultiplier, changeIndex, dlssFGMultiplierObservedLow.load(std::memory_order_relaxed),
            dlssFGMultiplierObservedHigh.load(std::memory_order_relaxed), origin);
}

void FGCompatibility::SetFSRFGMultiplier(int multiplier) {
    const int normalizedMultiplier = (multiplier >= 2 && multiplier <= 4) ? multiplier : 0;
    const int previousMultiplier = fsrFGMultiplier.exchange(normalizedMultiplier, std::memory_order_acq_rel);
    if (previousMultiplier != normalizedMultiplier) {
        HookLog("FG: FSR FG multiplier %d -> %d", previousMultiplier, normalizedMultiplier);
    }
}

void FGCompatibility::SetHeuristicFSRFGActive(bool active) {
    std::lock_guard transitionLock(fgApiTransitionLock);
    bool wasActive = heuristicFSRFGActive.exchange(active, std::memory_order_acq_rel);
    if (wasActive != active) {
        HookLog("FG: Heuristic FSR FG %s (dormant=%d)", active ? "ACTIVATED" : "DEACTIVATED",
                dormantMode.load() ? 1 : 0);

        // When heuristic FSR FG is confirmed, clear any DLSS FG API false positive.
        // Games like GTA5 Enhanced load Streamline modules even when using FSR FG,
        // and the DLSS FG API state may toggle transiently during the switch.
        if (active && dlssFGApiActive.load(std::memory_order_acquire)) {
            HookLog("FG: Clearing DLSS FG API state — heuristic FSR FG takes priority");
            UpdateDLSSFGActive(false, 0, DLSSFactorSource::kRequest);
        }

        // Enable metrics computation when FG is confirmed active.  Dormant mode
        // (default) suppresses UpdateMetrics/DetectPattern, so cachedOutputFPS,
        // cachedBaseFPS and cachedMultiplier are never computed.  Disabling dormant
        // mode lets the overlay display accurate base/display FPS for FSR FG.
        if (active && dormantMode.load()) {
            dormantMode.store(false, std::memory_order_release);
            HookLog("FG: Disabled dormant mode for heuristic FSR FG metrics");
        }

        HookLog("FG: Active type now %s", GetFGTypeName(GetActiveFGType()));
    }
}

void FGCompatibility::SetFSRFGActive(bool active) {
    std::lock_guard transitionLock(fgApiTransitionLock);
    bool wasActive = fsrFGApiActive.exchange(active, std::memory_order_acq_rel);
    if (active) {
        // Both callers of the active form are FFX context creations, i.e. the
        // API asserting a live FSR FG session. That releases any heuristic veto
        // left by an earlier authoritative disable, so a game that recreates its
        // context instead of re-enabling it is not held off. Only the disable
        // direction is latched, and only from an observed ffxConfigure.
        fsrFGAuthoritativeApiOff.store(false, std::memory_order_release);
        if (!wasActive) {
            if (directFFXApiConfirmed.exchange(false, std::memory_order_acq_rel)) {
                HookLog("FG: Cleared direct FFX API confirmation — FSR FG context recreated");
            }
        }
        if (fsrFGMultiplier.load(std::memory_order_acquire) < 2) {
            fsrFGMultiplier.store(2, std::memory_order_release);
        }
    } else {
        fsrFGMultiplier.store(0, std::memory_order_release);
        if (directFFXApiConfirmed.exchange(false, std::memory_order_acq_rel)) {
            HookLog("FG: Cleared direct FFX API confirmation — FSR FG turned OFF");
        }
        // Authoritative FSR OFF invalidates any stale heuristic.  A heuristic
        // latched during an earlier queue-change window must not survive into
        // the post-FSR teardown / DLSS comeback window or the overlay will be
        // skipped indefinitely (runtime=FSR_FG → skip separate GPU work).
        if (heuristicFSRFGActive.load(std::memory_order_acquire)) {
            heuristicFSRFGActive.store(false, std::memory_order_release);
            HookLog("FG: Clearing heuristic FSR FG state — authoritative FSR FG turned OFF");
        }
    }
    if (wasActive != active) {
        HookLog("FG: FSR FG API %s (dormant=%d)", active ? "ACTIVATED" : "DEACTIVATED", dormantMode.load() ? 1 : 0);

        if (active && dlssFGApiActive.load(std::memory_order_acquire)) {
            HookLog("FG: Clearing DLSS FG API state - FSR FG API takes priority");
            UpdateDLSSFGActive(false, 0, DLSSFactorSource::kRequest);
        }

        if (active && heuristicFSRFGActive.load(std::memory_order_acquire)) {
            heuristicFSRFGActive.store(false, std::memory_order_release);
            HookLog("FG: Clearing heuristic FSR FG state — authoritative FSR FG is active");
        }

        if (active && dormantMode.load()) {
            dormantMode.store(false, std::memory_order_release);
            HookLog("FG: Disabled dormant mode for FSR FG metrics");
        }

        HookLog("FG: Active type now %s", GetFGTypeName(GetActiveFGType()));
    }
}

void FGCompatibility::MarkDirectFFXApiConfirmation() {
    std::lock_guard transitionLock(fgApiTransitionLock);
    if (!fsrFGApiActive.load(std::memory_order_acquire)) {
        static std::atomic<int> s_skipLogCount{0};
        if (s_skipLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
            HookLog("FG: MarkDirectFFXApiConfirmation skipped — FSR FG API not active");
        }
        return;
    }

    if (!directFFXApiConfirmed.exchange(true, std::memory_order_acq_rel)) {
        HookLog("FG: Direct FFX API confirmation latched for current FSR FG activation");
    }
}

void FGCompatibility::NoteApplicationFrame(ce::fg_runtime::ApplicationFrameSource source) {
    ce::fg_runtime::OutputRatioWindow::Verdict verdict;
    bool titleMarkers = false;
    {
        std::lock_guard<std::mutex> lock(outputRatioLock);
        verdict = outputRatio.NoteFrame(source);
        titleMarkers = outputRatio.TitleMarkers();
        outputRatioSingle.store(outputRatio.Single(), std::memory_order_release);
    }
    if (!verdict.changed)
        return;
    // One line per verdict change; a game toggling between menu and play changes it twice per toggle.
    static std::atomic<uint32_t> s_changes{0};
    const uint32_t change = s_changes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (change <= 16 || (change % 64) == 0) {
        using ce::fg_runtime::ApplicationFrameSource;
        HookLog("FG: DLSS-G output ratio %s (outputs=%u frames=%u frameSource=%s change #%u)",
                verdict.single ? "about one output per frame - idle for pacing if the health report agrees"
                               : "generating or unproven",
                verdict.outputs, verdict.frames,
                ce::fg_runtime::ApplicationFrameSourceName(titleMarkers ? ApplicationFrameSource::kTitleMarker
                                                                        : ApplicationFrameSource::kPresentHook),
                change);
    }
}

void FGCompatibility::RecordFrame(int commandListsExecuted) {
    // Always track basic stats
    int64_t now = GetCurrentTimeUs();
    lastCmdListCount.store(commandListsExecuted);

    int idx = historyIndex.fetch_add(1, std::memory_order_relaxed) % WINDOW_SIZE;
    frameHistory[idx].timestampUs.store(now, std::memory_order_release);
    frameHistory[idx].commandLists.store(commandListsExecuted, std::memory_order_release);

    int total = totalFramesRecorded.fetch_add(1) + 1;

    bool isRealFrame = (commandListsExecuted > 0);
    if (isRealFrame) {
        consecutiveRealFrames.fetch_add(1);
        consecutiveInterpolatedFrames.store(0);
    } else {
        consecutiveInterpolatedFrames.fetch_add(1);
        consecutiveRealFrames.store(0);
    }

    // DORMANT MODE: Skip pattern-based detection and metrics
    if (dormantMode.load()) {
        // Minimal logging in dormant mode
        int logCount = debugLogCounter.fetch_add(1);
        if (logCount == 0) {
            HookLog("FG: Running in DORMANT mode - pattern detection disabled");
        }
        return;
    }

    // Active mode: Full pattern detection
    int logCount = debugLogCounter.fetch_add(1);
    if (logCount < 20 || (logCount % 300 == 0)) {
        FGType activeType = GetActiveFGType();
        HookLog(
            "Frame #%d: cmdLists=%d, isReal=%d, activeType=%s, apiDLSS=%d, "
            "apiFSR=%d, consReal=%d, consInterp=%d",
            total, commandListsExecuted, isRealFrame ? 1 : 0, GetFGTypeName(activeType), dlssFGApiActive.load() ? 1 : 0,
            fsrFGApiActive.load() ? 1 : 0, consecutiveRealFrames.load(), consecutiveInterpolatedFrames.load());
    }

    // Update metrics every 30 frames
    if (total % 30 == 0) {
        UpdateMetrics();
        DetectPattern();
    }

    if (consecutiveInterpolatedFrames.load() == 2 || consecutiveRealFrames.load() == 10) {
        UpdateMetrics();
        DetectPattern();
    }
}

void FGCompatibility::UpdateMetrics() {
    // DORMANT MODE: Skip metrics calculation
    if (dormantMode.load()) {
        return;
    }

    int64_t now = GetCurrentTimeUs();
    int64_t windowStartUs = now - 1000000;  // 1 second window

    int totalFrames = 0;
    int realFrames = 0;
    int64_t minTs = INT64_MAX;
    int64_t maxTs = 0;

    int currentHead = historyIndex.load(std::memory_order_acquire);
    int startIdx = currentHead % WINDOW_SIZE;

    int maxCmdLists = 0;
    for (int i = 0; i < WINDOW_SIZE; i++) {
        int64_t ts = frameHistory[i].timestampUs.load(std::memory_order_acquire);
        int cmd = frameHistory[i].commandLists.load(std::memory_order_acquire);
        if (ts > windowStartUs) {
            if (cmd > maxCmdLists) {
                maxCmdLists = cmd;
            }
        }
    }

    // With an explicit source classification the stored value is already the
    // verdict (1 = application-sourced, 0 = interposer-generated), so deriving a
    // threshold from the busiest frame in the window would reject every entry.
    const bool explicitSource = explicitSourceClassification.load(std::memory_order_acquire);
    int workThreshold = explicitSource ? 0 : ((maxCmdLists > 4) ? (maxCmdLists / 2) : 2);

    int lastRealLogicalIdx = -1;
    int intervalCounts[16] = {0};
    int totalIntervals = 0;
    int64_t previousPresentTs = 0;
    int64_t previousPresentGapUs = 0;
    int presentGapCount = 0;
    int contrastingPresentGapTransitions = 0;

    for (int i = 0; i < WINDOW_SIZE; i++) {
        int idx = (startIdx + i) % WINDOW_SIZE;

        int64_t ts = frameHistory[idx].timestampUs.load(std::memory_order_acquire);
        int cmd = frameHistory[idx].commandLists.load(std::memory_order_acquire);

        if (ts <= windowStartUs || ts > now)
            continue;

        totalFrames++;
        if (ts < minTs)
            minTs = ts;
        if (ts > maxTs)
            maxTs = ts;

        if (previousPresentTs > 0 && ts > previousPresentTs) {
            const int64_t presentGapUs = ts - previousPresentTs;
            if (ce::fg_runtime::HasContrastingPresentGaps(previousPresentGapUs, presentGapUs)) {
                contrastingPresentGapTransitions++;
            }
            previousPresentGapUs = presentGapUs;
            presentGapCount++;
        }
        if (ts > previousPresentTs) {
            previousPresentTs = ts;
        }

        if (cmd > workThreshold) {
            realFrames++;

            if (lastRealLogicalIdx != -1) {
                int interval = i - lastRealLogicalIdx;
                if (interval > 0 && interval < 16) {
                    intervalCounts[interval]++;
                    totalIntervals++;
                }
            }
            lastRealLogicalIdx = i;
        }
    }

    if (totalFrames < 10) {
        return;
    }

    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    float durationS = (maxTs - minTs) / 1000000.0f;
    if (durationS < 0.1f) {
        return;
    }

    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    float outputFPS = totalFrames / durationS;
    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    float baseFPS = realFrames / durationS;

    cachedOutputFPS.store(outputFPS);
    cachedBaseFPS.store(baseFPS);

    int mult = 1;
    if (totalIntervals > 5) {
        int bestInterval = 1;
        int maxCount = 0;

        for (int k = 1; k < 16; k++) {
            if (intervalCounts[k] > maxCount) {
                maxCount = intervalCounts[k];
                bestInterval = k;
            }
        }

        float confidence = (float)maxCount / (float)totalIntervals;

        if (confidence > 0.4f) {
            mult = bestInterval;
        } else {
            mult = cachedMultiplier.load();
        }

        if (mult > 4)
            mult = 4;
    } else {
        if (realFrames > 0) {
            float ratio = (float)totalFrames / (float)realFrames;
            if (ratio >= 3.5f)
                mult = 4;
            else if (ratio >= 2.5f)
                mult = 3;
        }
    }

    const bool nvPresentLoaded = nvPresentDetected.load(std::memory_order_acquire);
    const bool smoothMotionWorkPopulation =
        ce::fg_runtime::HasNvidiaSmoothMotion2xPopulation(nvPresentLoaded, totalFrames, realFrames);
    const bool smoothMotionPairedCadence = ce::fg_runtime::HasNvidiaSmoothMotionPairedPresentCadence(
        nvPresentLoaded, presentGapCount, contrastingPresentGapTransitions);
    const bool retainConfirmedSmoothMotion =
        ce::fg_runtime::ShouldRetainConfirmedNvidiaSmoothMotion(CaptureDetectionSnapshot());
    if (smoothMotionWorkPopulation || smoothMotionPairedCadence || retainConfirmedSmoothMotion) {
        mult = 2;
    }

    int prevMult = cachedMultiplier.exchange(mult);

    if (prevMult != mult && (prevMult == 1 || mult == 1 || prevMult != mult)) {
        HookLog(
            "FG: Multiplier changed %d -> %d (output=%.1f, base=%.1f, real=%d, "
            "total=%d, smWork=%d, smCadence=%d, gapContrast=%d/%d)",
            prevMult, mult, outputFPS, baseFPS, realFrames, totalFrames, smoothMotionWorkPopulation ? 1 : 0,
            smoothMotionPairedCadence ? 1 : 0, contrastingPresentGapTransitions, presentGapCount);
    }
}

void FGCompatibility::DetectPattern() {
    // DORMANT MODE: Skip pattern detection entirely
    if (dormantMode.load()) {
        return;
    }

    const auto snapshot = CaptureDetectionSnapshot();
    const int mult = cachedMultiplier.load(std::memory_order_acquire);
    const bool patternEligible = ce::fg_runtime::CanEvaluateNvidiaSmoothMotionPattern(snapshot);
    // The windows decide once they can. This pass re-detected 40-100 ms after every window that said otherwise, which
    // made the status flip twice a second (20261106_171629).
    if (mult == 2 && patternEligible && !interposerCadenceDecided.load(std::memory_order_acquire)) {
        int confirmCount = nvidiaSMConfirmCount.load(std::memory_order_acquire);
        if (confirmCount < NVIDIA_SM_CONFIRM_THRESHOLD) {
            confirmCount = nvidiaSMConfirmCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
        if (confirmCount >= NVIDIA_SM_CONFIRM_THRESHOLD) {
            if (!nvidiaSmoothMotionDetected.exchange(true, std::memory_order_acq_rel)) {
                HookLog("FG: NVIDIA Smooth Motion detected (2x multiplier confirmed)");
            }
        }
    } else if (!patternEligible) {
        nvidiaSMConfirmCount.store(0, std::memory_order_release);
        if (nvidiaSmoothMotionDetected.exchange(false, std::memory_order_acq_rel)) {
            HookLog("FG: NVIDIA Smooth Motion superseded by another FG signal, resetting to None");
        }
    }
    // Preserve partial confirmation across cap, scene, and driver-pacing
    // changes. Only explicit competing FG evidence resets the NvPresent epoch.
}

void FGCompatibility::SetXeFGState(bool presenterActive, bool enabled, int interpolatedFrames) {
    const int frames = interpolatedFrames >= 1 ? interpolatedFrames : 1;
    const bool wasPresenter = xefgPresenterActive.exchange(presenterActive, std::memory_order_acq_rel);
    const bool wasEnabled = xefgEnabled.exchange(enabled, std::memory_order_acq_rel);
    const int wasFrames = xefgInterpolatedFrames.exchange(frames, std::memory_order_acq_rel);
    if (!presenterActive || !enabled || !wasEnabled) {
        xefgMeasuredMultiplier.store(0, std::memory_order_release);
        xefgMeasuredNotGenerating.store(false, std::memory_order_release);
    }
    if (wasPresenter != presenterActive || wasEnabled != enabled || wasFrames != frames) {
        HookLog("FG: XeFG presenter=%d->%d generation=%d->%d interpolatedFrames=%d->%d (configured %dx)",
                wasPresenter ? 1 : 0, presenterActive ? 1 : 0, wasEnabled ? 1 : 0, enabled ? 1 : 0, wasFrames, frames,
                frames + 1);
    }
}

void FGCompatibility::NoteXeFGCadence(const ce::present_interposer::CadenceVerdict& verdict) {
    // A changed verdict always logs: the windows after the first few said nothing about Talos's menu (20261104_183540).
    static std::atomic<uint32_t> s_windows{0};
    const uint32_t window = s_windows.fetch_add(1, std::memory_order_relaxed) + 1;
    static ce::log_meter::ChangeGate s_verdicts;
    const auto changedVerdict = s_verdicts.Observe(ce::log_meter::FieldKey(
        verdict.decided, verdict.generating, verdict.multiplier, verdict.applicationStopped));
    if (changedVerdict || ce::log_meter::ShouldLogCadence(window, 5, 60)) {
        HookLogImportant("XeFG: output cadence window #%u - application=%.1f fps output=%.1f fps generating=%d "
                         "multiplier=%d decided=%d applicationStopped=%d",
                         window, verdict.applicationFps, verdict.outputFps, verdict.generating ? 1 : 0,
                         verdict.multiplier, verdict.decided ? 1 : 0, verdict.applicationStopped ? 1 : 0);
    }
    xefgMeasuredOutputFps.store(verdict.outputFps, std::memory_order_release);
    xefgMeasuredApplicationFps.store(verdict.applicationFps, std::memory_order_release);
    const bool enabled = xefgEnabled.load(std::memory_order_acquire);
    const int measured = verdict.generating && enabled ? verdict.multiplier : 0;
    const int configured = xefgInterpolatedFrames.load(std::memory_order_acquire) + 1;
    // XeFG generates at most what it was told to. A hitch leaves a window with more outputs than present IDs, which read
    // 3x for a second with 2x configured (application=25.7 output=85.9, 20261104_210842). Below the configured factor
    // the measurement stands: XeFG can deliver less than was asked.
    const int published = measured < configured ? measured : configured;
    xefgMeasuredMultiplier.store(published, std::memory_order_release);
    // An undecided window says nothing, so the configured factor stands: a game below 20 fps generates all the same.
    const bool notGenerating = enabled && verdict.decided && !verdict.generating;
    if (xefgMeasuredNotGenerating.exchange(notGenerating, std::memory_order_acq_rel) != notGenerating) {
        HookLogImportant("FG: XeFG is enabled and %s", notGenerating ? "generates nothing" : "may generate again");
    }
    static ce::log_meter::ChangeGate s_divergence;
    const bool diverged = measured >= 2 && measured != configured;
    const auto logVerdict = s_divergence.Observe(ce::log_meter::FieldKey(diverged, measured, configured));
    if (logVerdict && (diverged || measured >= 2)) {
        HookLog("FG: XeFG output cadence %s the configured factor (measured=%dx configured=%dx published=%dx "
                "output=%.1f fps application=%.1f fps)%s",
                diverged ? "DIVERGES from" : "matches", measured, configured, published, verdict.outputFps,
                verdict.applicationFps, ce::log_meter::SuppressedNote(logVerdict.suppressed).c_str());
    }
}

int FGCompatibility::ResolveXeFGMultiplier() const {
    const int measured = xefgMeasuredMultiplier.load(std::memory_order_acquire);
    if (measured >= 2) {
        return measured;
    }
    return xefgInterpolatedFrames.load(std::memory_order_acquire) + 1;
}

void FGCompatibility::DetectNvidiaSmoothMotion() {
    // Called externally to trigger SM detection
    // The actual detection happens in DetectPattern() based on frame analysis
    // Also check for NvPresent64.dll module presence
    CheckForNvPresent();
}

void FGCompatibility::MarkNvPresentLoaded() {
    const bool wasDetected = nvPresentDetected.exchange(true, std::memory_order_acq_rel);
    const bool wasDormant = dormantMode.exchange(false, std::memory_order_acq_rel);
    if (wasDormant) {
        HookLog("FG: Disabled dormant mode for NVIDIA Smooth Motion pattern analysis");
    }
    if (!wasDetected) {
        HookLog(
            "FG: NvPresent64.dll detected — NVIDIA Smooth Motion compatibility "
            "enabled");
    }
}

void FGCompatibility::CheckForNvPresent() {
    // Already detected — no need to re-check
    if (nvPresentDetected.load(std::memory_order_acquire))
        return;

    // Throttle checks to at most once per second when not yet detected.
    // NvPresent64 may load after our hook is installed.
    static std::atomic<ULONGLONG> s_lastCheckTick{0};
    ULONGLONG nowTick = ce::hook_clock::TickCount64();
    ULONGLONG lastTick = s_lastCheckTick.load(std::memory_order_acquire);
    if (nvPresentChecked.load(std::memory_order_acquire) && lastTick != 0 && nowTick - lastTick < 1000) {
        return;
    }
    s_lastCheckTick.store(nowTick, std::memory_order_release);
    nvPresentChecked.store(true, std::memory_order_release);

    HMODULE hNvPresent = GetModuleHandleW(L"NvPresent64.dll");
    if (!hNvPresent)
        hNvPresent = GetModuleHandleW(L"NvPresent32.dll");

    if (hNvPresent) {
        MarkNvPresentLoaded();
    }
}

void FGCompatibility::OnSwapchainRecreation() {
    int count = swapchainRecreationCount.fetch_add(1) + 1;
    int64_t now = GetCurrentTimeUs();
    int64_t lastTime = lastSwapchainRecreationTime.exchange(now);
    int64_t deltaMs = (now - lastTime) / 1000;

    FGType runtime = GetActiveFGType();

    HookLog("FG: Swapchain recreation #%d (delta=%lldms, runtime=%s, dormant=%d)", count, deltaMs,
            GetFGTypeName(runtime), dormantMode.load() ? 1 : 0);

    consecutiveRealFrames.store(0);
    consecutiveInterpolatedFrames.store(0);
}

void FGCompatibility::OnDeviceChange() {
    HookLog("FG: Device change detected (dormant=%d)", dormantMode.load() ? 1 : 0);
    consecutiveRealFrames.store(0);
    consecutiveInterpolatedFrames.store(0);
    nvidiaSMConfirmCount.store(0);
}

void FGCompatibility::LogStatus() const {
    FGType active = GetActiveFGType();
    HookLog(
        "FG Status: active=%s, apiDLSS=%d, apiFSR=%d, mult=%d, "
        "outputFPS=%.1f, baseFPS=%.1f, dormant=%d",
        GetFGTypeName(active), dlssFGApiActive.load() ? 1 : 0, fsrFGApiActive.load() ? 1 : 0, GetFGMultiplier(),
        cachedOutputFPS.load(), cachedBaseFPS.load(), dormantMode.load() ? 1 : 0);
}

// C-linkage exports
extern "C" {
void FG_SetDLSSActive(bool active) {
    g_FGCompat.SetDLSSFGActive(active);
}

void FG_SetFSRActive(bool active) {
    g_FGCompat.SetFSRFGActive(active);
}
}
