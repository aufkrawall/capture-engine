#include "dx12_hook_internal.h"
#include "dx12_runtime_swapchain.h"
#include "hook/fg/fg_presenter.h"
#include "hook/runtime/hook_clock.h"

namespace {

ce::capture_policy::FinalOutputTimelineState g_finalOutputTimeline;
CaptureCadenceGateState g_finalOutputCadenceGate;
std::atomic<uint32_t> g_skippedFinalOutputs{0};
ce::capture_policy::FinalOutputTimelineState g_runtimeOutputTimeline;
CaptureCadenceGateState g_runtimeOutputCadenceGate;

int64_t GetQpcFrequency() {
    static const int64_t frequency = []() {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) ? value.QuadPart : 0;
    }();
    return frequency;
}

int64_t GetCurrentQpc() {
    LARGE_INTEGER value{};
    ce::hook_clock::QueryCounter(&value);
    return value.QuadPart;
}

int64_t QpcDeltaToUs(int64_t deltaQpc, int64_t qpcFrequency) {
    if (qpcFrequency <= 0)
        return 0;
    return (deltaQpc / qpcFrequency) * 1'000'000 +
           ((deltaQpc % qpcFrequency) * 1'000'000) / qpcFrequency;
}

float GetObservedFinalOutputFps() {
    if (auto* metrics = DXGIShared::GetPerformanceMetrics()) {
        const float presentationFps = metrics->GetCurrentFPS();
        if (presentationFps >= 10.0f && presentationFps <= 1000.0f)
            return presentationFps;
    }

    const float detectedOutputFps = g_FGCompat.GetOutputFPS();
    if (detectedOutputFps >= 10.0f && detectedOutputFps <= 1000.0f)
        return detectedOutputFps;

    return 60.0f * static_cast<float>(std::clamp(g_FGCompat.GetFGMultiplier(), 2, kMaxDLSSFGMultiplier));
}

float GetObservedRuntimeOwnedOutputFps() {
    const float detectedOutputFps = g_FGCompat.GetOutputFPS();
    if (detectedOutputFps >= 10.0f && detectedOutputFps <= 1000.0f)
        return detectedOutputFps;

    if (auto* metrics = DXGIShared::GetPerformanceMetrics()) {
        const float presentationFps = metrics->GetCurrentFPS();
        if (presentationFps >= 10.0f && presentationFps <= 1000.0f) {
            if (ce::fg_presenter::HasRuntimeInputBoundary()) {
                const float mult =
                    static_cast<float>(std::clamp(g_FGCompat.GetFGMultiplier(), 2, kMaxDLSSFGMultiplier));
                return std::min(1000.0f, presentationFps * mult);
            }
            return presentationFps;
        }
    }

    return 60.0f * static_cast<float>(std::clamp(g_FGCompat.GetFGMultiplier(), 2, kMaxDLSSFGMultiplier));
}

}  // namespace

void DX12_NoteSkippedStreamlineFinalOutput() {
    if (!DXGIShared::IsPostSLFinalOutputPresentCallback() ||
        !DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire))
        return;
    g_finalOutputTimeline.callbacksSinceSourcePresent.fetch_add(1, std::memory_order_relaxed);
    g_skippedFinalOutputs.fetch_add(1, std::memory_order_relaxed);
    g_FGCompat.NoteRuntimeOutput();
}

DX12FinalOutputCapturePlan DX12_PlanStreamlineFinalOutputCapture(SharedMemoryLayout* shm,
                                                                 const OverlayConfig& overlayConfig,
                                                                 bool streamlineFGRunning) {
    DX12FinalOutputCapturePlan plan;
    // Publish route capability before captureRequested becomes live. Media's
    // inject handshake can arrive several seconds after capture sync begins;
    // deriving source semantics from that handshake made the limiter retarget
    // from final-output 120 to base-frame 120 (driver 480 under 4x MFG).
    DX12_ShouldUseStreamlineFinalOutputCapture();
    const auto captureRoute = ce::dx12_overlay_policy::ChoosePostSLPresentedCaptureRoute(
        DXGIShared::IsPostSLFinalOutputPresentCallback(), streamlineFGRunning);
    if (captureRoute == ce::dx12_overlay_policy::PostSLPresentedCaptureRoute::kNone)
        return plan;

    plan.captureCandidate = shm && g_IPC && g_IPC->IsRecording() &&
                            shm->runtimeState.IsInjectVideoCaptureRequested();
    plan.includeOverlay = overlayConfig.showOverlay && overlayConfig.captureIncludeOverlay;
    plan.basePresentedOutput =
        captureRoute == ce::dx12_overlay_policy::PostSLPresentedCaptureRoute::kSuspendedBaseOutput;
    if (plan.basePresentedOutput) {
        // The proven PostSL queue still owns ordering while DLSS-G is suspended,
        // but this is a base Present. A zero timestamp and no final-output flag
        // preserve the ordinary capture clock across the media transition.
        static std::atomic<uint64_t> s_suspendedOutputPlanCount{0};
        const uint64_t planCount = s_suspendedOutputPlanCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (planCount <= 20 || (planCount % 300) == 0) {
            HookLogImportant(
                "DX12: Suspended Streamline output #%llu planned on PostSL ordering route "
                "(capture=%d includeOverlay=%d flags=base)",
                static_cast<unsigned long long>(planCount), plan.captureCandidate ? 1 : 0,
                plan.includeOverlay ? 1 : 0);
        }
        return plan;
    }

    if (ce::capture_policy::UpdateFinalOutputCaptureEpoch(g_finalOutputTimeline,
                                                           plan.captureCandidate)) {
        g_finalOutputCadenceGate.Reset();
        g_skippedFinalOutputs.store(0, std::memory_order_release);
        HookLogImportant("DX12: Final Streamline output clock reset for new recording capture epoch");
    }

    const int64_t qpcFrequency = GetQpcFrequency();
    const int64_t callbackQpc = GetCurrentQpc();
    const float outputFps = GetObservedFinalOutputFps();
    const uint32_t skippedOutputs = g_skippedFinalOutputs.exchange(0, std::memory_order_acq_rel);
    for (uint32_t i = 0; i < skippedOutputs; ++i)
        ce::capture_policy::AdvanceFinalOutputTimelineForSkippedOutput(g_finalOutputTimeline, qpcFrequency, outputFps);
    plan.metadata.timestampQpc = ce::capture_policy::NextFinalOutputTimestampQpc(
        g_finalOutputTimeline, callbackQpc, qpcFrequency, outputFps, true, &plan.clampedVirtualLead);
    g_FGCompat.NoteRuntimeOutput();  // counted where the timeline counts it into its source group
    plan.estimatedIntervalUs =
        QpcDeltaToUs(g_finalOutputTimeline.estimatedIntervalQpc.load(std::memory_order_relaxed), qpcFrequency);
    plan.metadata.captureFlags = SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT;
    if (shm) {
        const auto watermark =
            ce::capture_policy::CaptureDisplayTimingPublicationWatermark(shm->displayTiming);
        if (watermark) {
            plan.metadata.displayTimingSequence = watermark.sequence;
            plan.metadata.displayTimingGeneration = watermark.generation;
            plan.metadata.captureFlags |= SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
        }
    }
    static std::atomic<uint64_t> s_planCount{0};
    const uint64_t planCount = s_planCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (planCount <= 10 || (planCount % 600) == 0) {
        const int64_t virtualLeadQpc = plan.metadata.timestampQpc - callbackQpc;
        const int64_t virtualLeadUs = QpcDeltaToUs(virtualLeadQpc, qpcFrequency);
        const int64_t maxVirtualLeadUs = QpcDeltaToUs(
            g_finalOutputTimeline.maxVirtualLeadQpc.exchange(0, std::memory_order_relaxed), qpcFrequency);
        const int64_t intervalUs = QpcDeltaToUs(
            g_finalOutputTimeline.estimatedIntervalQpc.load(std::memory_order_relaxed), qpcFrequency);
        HookLogImportant(
            "DX12: Final Streamline output #%llu planned (capture=%d includeOverlay=%d timestamp=%lld "
            "displayWatermark=%llu generation=%u skippedCallbacks=%u outputFps=%.1f multiplier=%d "
            "intervalUs=%lld virtualLeadUs=%lld maxVirtualLeadUs=%lld sourceExpiry=%llu leadClamps=%llu "
            "causalAnchors=%llu maxCausalAnchorUs=%lld)",
            static_cast<unsigned long long>(planCount), plan.captureCandidate ? 1 : 0,
            plan.includeOverlay ? 1 : 0, static_cast<long long>(plan.metadata.timestampQpc),
            static_cast<unsigned long long>(plan.metadata.displayTimingSequence),
            plan.metadata.displayTimingGeneration, skippedOutputs, outputFps, g_FGCompat.GetFGMultiplier(),
            static_cast<long long>(intervalUs), static_cast<long long>(virtualLeadUs),
            static_cast<long long>(maxVirtualLeadUs),
            static_cast<unsigned long long>(
                g_finalOutputTimeline.sourceGroupExpiryCount.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_finalOutputTimeline.virtualLeadClampCount.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_finalOutputTimeline.causalAnchorCount.load(std::memory_order_relaxed)),
            static_cast<long long>(QpcDeltaToUs(
                g_finalOutputTimeline.maxCausalAnchorQpc.exchange(0, std::memory_order_relaxed), qpcFrequency)));
    }
    return plan;
}

bool DX12_TryClaimStreamlineFinalOutputCapture(DX12FinalOutputCapturePlan& plan) {
    if (plan.claimEvaluated)
        return false;
    plan.claimEvaluated = true;
    if (!plan.captureCandidate)
        return false;

    if (plan.basePresentedOutput) {
        // Claim the present before cadence evaluation so the later normal route
        // cannot publish the same output (or consume a second cadence budget).
        DXGIShared::MarkPostSLPresentedOutputCaptureRouted();
        return !ShouldSkipCaptureForTargetCadence();
    }

    SharedMemoryLayout* shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    const int64_t timestampUs = DisplayTimingQpcToUs(plan.metadata.timestampQpc, GetQpcFrequency());
    return !ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(
        shm, "DX12 PostSL final output", timestampUs, g_finalOutputCadenceGate, plan.clampedVirtualLead,
        plan.estimatedIntervalUs, ce::capture_policy::kFinalOutputCfrPublicationHeadroomPermille);
}

void DX12_ObserveApplicationSourcePresentTiming() {
    if (auto* metrics = DXGIShared::GetPerformanceMetrics(); metrics && metrics->IsFGActive())
        metrics->ObserveApplicationPresent(PerfLogger::GetQpcUs());
    if (DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire)) {
        ce::capture_policy::ObserveFinalOutputSourcePresent(g_finalOutputTimeline, GetCurrentQpc(), GetQpcFrequency());
        g_FGCompat.NoteApplicationFrame(ce::fg_runtime::ApplicationFrameSource::kPresentHook);
    }
}

void DX12_ResetStreamlineFinalOutputCaptureTiming(const char* reason) {
    ce::capture_policy::ResetFinalOutputTimeline(g_finalOutputTimeline);
    g_finalOutputCadenceGate.Reset();
    g_skippedFinalOutputs.store(0, std::memory_order_release);
    g_SharedFpsLimiter.SetInjectFinalOutputCaptureAvailable(false);
    HookLogImportant("DX12: Reset final Streamline output capture timing (%s)", reason ? reason : "state change");
}

bool DX12_ShouldUseStreamlineFinalOutputCapture() {
    const bool available =
        DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire) &&
        g_PostSLLifecycle.RouteActive() &&
        g_PostSLLifecycle.RouteConfirmed() &&
        g_PostSLLifecycle.CallbacksEnabled() &&
        DXGIShared::g_PostSLOverlayRenderCallback.load(std::memory_order_acquire) != nullptr &&
        !HookOverlayObserverOnlyEnabled() && !dx12_hook_g_DeviceRemoved.load(std::memory_order_acquire);
    g_SharedFpsLimiter.SetInjectFinalOutputCaptureAvailable(available || DX12_IsNoCallbackFSRFinalOutputCaptureAvailable());
    return available;
}

bool DX12_IsRuntimeOwnedFinalOutputCaptureGenerating() {
    return ce::fg_presenter::HasRuntimeOwnedOutputPresenter() &&
           g_FGCompat.GetRuntimeMode() == ce::fg_runtime::RuntimeMode::kXeFG && g_FGCompat.IsFGActive() &&
           !dx12_hook_g_DeviceRemoved.load(std::memory_order_acquire);
}

bool DX12_ShouldUseRuntimeOwnedFinalOutputCapture() {
    return !DX12_ShouldUseStreamlineFinalOutputCapture() && DX12_IsRuntimeOwnedFinalOutputCaptureGenerating();
}

void DX12_ObserveRuntimeOwnedOutputSourcePresent() {
    if (!ce::fg_presenter::HasRuntimeOwnedOutputPresenter())
        return;
    ce::capture_policy::ObserveFinalOutputSourcePresent(g_runtimeOutputTimeline, GetCurrentQpc(), GetQpcFrequency());
}

void DX12_ResetRuntimeOwnedOutputCaptureTiming(const char* reason) {
    // Reset only the clock/interval state and keep captureEpochActive intact: during a live
    // recording (e.g. xefgSwapChainSetNumInterpolatedFrames 2x -> 4x), clearing captureEpochActive
    // caused the next output's UpdateFinalOutputCaptureEpoch(true) to run a second reset after
    // Frame 0's SetPresentId had already recorded lastSourcePresentQpc, delaying source-group
    // convergence by an extra frame and tripping the virtual-lead clamp. Non-generating or idle
    // frames still close captureEpochActive via DX12_PlanRuntimeOwnedOutputCapture.
    ce::capture_policy::ResetFinalOutputTimelineClock(g_runtimeOutputTimeline);
    g_runtimeOutputCadenceGate.Reset();
    HookLogImportant("DX12: Reset runtime-owned final-output capture timing (%s)", reason ? reason : "state change");
}

bool DX12_PlanRuntimeOwnedOutputCapture(SharedMemoryLayout* shm, bool generating, FrameCaptureMetadata* outMetadata,
                                        bool* outShouldCapture) {
    const bool captureCandidate =
        generating && shm && g_IPC && g_IPC->IsRecording() && shm->runtimeState.IsInjectVideoCaptureRequested();
    if (ce::capture_policy::UpdateFinalOutputCaptureEpoch(g_runtimeOutputTimeline, captureCandidate)) {
        g_runtimeOutputCadenceGate.Reset();
        HookLogImportant("DX12: Final runtime-owned output clock reset for new recording capture epoch");
    }
    if (!captureCandidate || !outMetadata || !outShouldCapture)
        return false;

    const int64_t qpcFrequency = GetQpcFrequency();
    const int64_t callbackQpc = GetCurrentQpc();
    const float outputFps = GetObservedRuntimeOwnedOutputFps();
    bool clampedVirtualLead = false;
    outMetadata->timestampQpc = ce::capture_policy::NextFinalOutputTimestampQpc(
        g_runtimeOutputTimeline, callbackQpc, qpcFrequency, outputFps, true, &clampedVirtualLead);
    const int64_t estimatedIntervalUs =
        QpcDeltaToUs(g_runtimeOutputTimeline.estimatedIntervalQpc.load(std::memory_order_relaxed), qpcFrequency);
    outMetadata->captureFlags = SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT;
    outMetadata->displayTimingSequence = 0;
    outMetadata->displayTimingGeneration = 0;
    if (const auto watermark = ce::capture_policy::CaptureDisplayTimingPublicationWatermark(shm->displayTiming)) {
        outMetadata->displayTimingSequence = watermark.sequence;
        outMetadata->displayTimingGeneration = watermark.generation;
        outMetadata->captureFlags |= SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
    }

    const int64_t timestampUs = DisplayTimingQpcToUs(outMetadata->timestampQpc, qpcFrequency);
    *outShouldCapture = !ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(
        shm, "DX12 runtime final output", timestampUs, g_runtimeOutputCadenceGate, clampedVirtualLead,
        estimatedIntervalUs, ce::capture_policy::kFinalOutputCfrPublicationHeadroomPermille);

    static std::atomic<uint64_t> s_runtimePlanCount{0};
    const uint64_t planCount = s_runtimePlanCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (planCount <= 10 || (planCount % 600) == 0) {
        const int64_t virtualLeadUs = QpcDeltaToUs(outMetadata->timestampQpc - callbackQpc, qpcFrequency);
        const int64_t maxVirtualLeadUs = QpcDeltaToUs(
            g_runtimeOutputTimeline.maxVirtualLeadQpc.exchange(0, std::memory_order_relaxed), qpcFrequency);
        HookLogImportant(
            "DX12: Final runtime-owned output #%llu planned (capture=%d timestamp=%lld "
            "displayWatermark=%llu generation=%u outputFps=%.1f multiplier=%d intervalUs=%lld "
            "virtualLeadUs=%lld maxVirtualLeadUs=%lld sourceExpiry=%llu leadClamps=%llu causalAnchors=%llu)",
            static_cast<unsigned long long>(planCount), *outShouldCapture ? 1 : 0,
            static_cast<long long>(outMetadata->timestampQpc),
            static_cast<unsigned long long>(outMetadata->displayTimingSequence), outMetadata->displayTimingGeneration,
            outputFps, g_FGCompat.GetFGMultiplier(), static_cast<long long>(estimatedIntervalUs),
            static_cast<long long>(virtualLeadUs), static_cast<long long>(maxVirtualLeadUs),
            static_cast<unsigned long long>(
                g_runtimeOutputTimeline.sourceGroupExpiryCount.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_runtimeOutputTimeline.virtualLeadClampCount.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_runtimeOutputTimeline.causalAnchorCount.load(std::memory_order_relaxed)));
    }
    return true;
}
