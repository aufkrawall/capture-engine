#include "vulkan_final_output_capture.h"

#include "hook/pacing/capture_pacing.h"
#include "layer_main.h"
#include "vulkan_layer_internal.h"

namespace {

int64_t GetQpcFrequency() {
    static const int64_t frequency = []() {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) ? value.QuadPart : 0;
    }();
    return frequency;
}

int64_t GetCurrentQpc() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

int64_t QpcDeltaToUs(int64_t deltaQpc, int64_t qpcFrequency) {
    if (qpcFrequency <= 0)
        return 0;
    return (deltaQpc / qpcFrequency) * 1'000'000 +
           ((deltaQpc % qpcFrequency) * 1'000'000) / qpcFrequency;
}

}  // namespace

ce::dlss_fg_publication::Snapshot ReadSharedFinalOutputPublication(SharedMemoryLayout* sharedMemory) {
    if (!sharedMemory)
        return {};
    const uint64_t claim = sharedMemory->runtimeState.vulkanLayerClaim.load(std::memory_order_acquire);
    const ce::dlss_fg_publication::Snapshot snapshot =
        sharedMemory->dlssState.ReadFGStateForProcess(GetCurrentProcessId(), claim);
    // The claim is what decides ownership, so a host that republished it while the
    // state was being read leaves nothing this process may act on.
    if (sharedMemory->runtimeState.vulkanLayerClaim.load(std::memory_order_acquire) != claim)
        return {};
    return snapshot;
}

float ObservedFinalOutputFps(VkDevice queueDevice, int finalOutputMultiplier) {
    if (auto* metrics = GetOverlayPerformanceMetrics(queueDevice)) {
        const float presentationFps = metrics->GetCurrentFPS();
        if (presentationFps >= 10.0f && presentationFps <= 1000.0f)
            return presentationFps;
    }
    const float detectedOutputFps = g_FGCompat.GetOutputFPS();
    if (detectedOutputFps >= 10.0f && detectedOutputFps <= 1000.0f)
        return detectedOutputFps;
    return 60.0f * static_cast<float>((std::min)((std::max)(finalOutputMultiplier, 2), kMaxDLSSFGMultiplier));
}

void LogCapturedFinalOutput(VulkanFinalOutputCaptureState& state, const FrameCaptureMetadata& metadata,
                            const VulkanFinalOutputCapturePlan& plan, float outputFps, int multiplier) {
    static std::atomic<uint64_t> s_captureCount{0};
    const uint64_t captureCount = s_captureCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (captureCount > 10 && (captureCount % 600) != 0)
        return;
    const int64_t qpcFrequency = GetQpcFrequency();
    const int64_t maxVirtualLeadUs =
        QpcDeltaToUs(state.timeline.maxVirtualLeadQpc.exchange(0, std::memory_order_relaxed), qpcFrequency);
    const int64_t intervalUs =
        QpcDeltaToUs(state.timeline.estimatedIntervalQpc.load(std::memory_order_relaxed), qpcFrequency);
    LayerLog(
        "Vulkan Layer: captured generated final output #%llu "
        "(timestamp=%lld displaySequence=%llu/%u skipped=%u outputFps=%.1f multiplier=%d "
        "intervalUs=%lld virtualLeadUs=%lld maxVirtualLeadUs=%lld sourceExpiry=%llu leadClamps=%llu "
        "causalAnchors=%llu)",
        static_cast<unsigned long long>(captureCount), static_cast<long long>(metadata.timestampQpc),
        static_cast<unsigned long long>(metadata.displayTimingSequence), metadata.displayTimingGeneration,
        plan.skippedOutputs, outputFps, multiplier, static_cast<long long>(intervalUs),
        static_cast<long long>(plan.virtualLeadUs), static_cast<long long>(maxVirtualLeadUs),
        static_cast<unsigned long long>(state.timeline.sourceGroupExpiryCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(state.timeline.virtualLeadClampCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(state.timeline.causalAnchorCount.load(std::memory_order_relaxed)));
}

VulkanFinalOutputCapturePlan PlanVulkanFinalOutputCapture(VulkanFinalOutputCaptureState& state,
                                                          SharedMemoryLayout* sharedMemory,
                                                          float observedOutputFps,
                                                          bool startsMeteredBatch,
                                                          bool meteredBatchOutput) {
    VulkanFinalOutputCapturePlan plan;
    std::unique_lock<std::mutex> planningLock(state.planningMutex, std::try_to_lock);
    if (!planningLock.owns_lock()) {
        state.skippedOutputs.fetch_add(1, std::memory_order_relaxed);
        if (meteredBatchOutput)
            state.timeline.callbacksSinceSourcePresent.fetch_add(1, std::memory_order_relaxed);
        const uint64_t total =
            state.planningContentionTotal.fetch_add(1, std::memory_order_relaxed) + 1;
        if (sharedMemory)
            sharedMemory->runtimeState.injectProducerCaptureLockDrops.fetch_add(1, std::memory_order_relaxed);
        if (total <= 10 || (total % 1000) == 0) {
            LayerLog("Vulkan Layer: final-output capture planning contention skipped output #%llu",
                     static_cast<unsigned long long>(total));
        }
        return plan;
    }

    const int64_t qpcFrequency = GetQpcFrequency();
    const int64_t callbackQpc = GetCurrentQpc();
    if (ce::capture_policy::UpdateFinalOutputCaptureEpoch(
            state.timeline, sharedMemory &&
                                sharedMemory->runtimeState.IsInjectVideoCaptureRequested())) {
        state.cadenceGate.Reset();
        state.skippedOutputs.store(0, std::memory_order_release);
        LayerLog("Vulkan Layer: final-output clock reset for new recording capture epoch");
    }
    if (startsMeteredBatch) {
        ce::capture_policy::ObserveFinalOutputSourcePresent(state.timeline, callbackQpc,
                                                            qpcFrequency);
    }
    plan.skippedOutputs = state.skippedOutputs.exchange(0, std::memory_order_acq_rel);
    for (uint32_t index = 0; index < plan.skippedOutputs; ++index) {
        ce::capture_policy::AdvanceFinalOutputTimelineForSkippedOutput(state.timeline, qpcFrequency,
                                                                       observedOutputFps);
    }
    bool clampedVirtualLead = false;
    plan.metadata.timestampQpc = ce::capture_policy::NextFinalOutputTimestampQpc(
        state.timeline, callbackQpc, qpcFrequency, observedOutputFps, meteredBatchOutput, &clampedVirtualLead);
    const int64_t estimatedIntervalUs =
        QpcDeltaToUs(state.timeline.estimatedIntervalQpc.load(std::memory_order_relaxed), qpcFrequency);
    plan.consumedOrdinal = true;
    plan.virtualLeadUs = QpcDeltaToUs(plan.metadata.timestampQpc - callbackQpc, qpcFrequency);
    plan.metadata.captureFlags = SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT;
    if (sharedMemory) {
        const auto watermark =
            ce::capture_policy::CaptureDisplayTimingPublicationWatermark(sharedMemory->displayTiming);
        if (watermark) {
            plan.metadata.displayTimingSequence = watermark.sequence;
            plan.metadata.displayTimingGeneration = watermark.generation;
            plan.metadata.captureFlags |= SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
        }
    }

    const int64_t timestampUs = DisplayTimingQpcToUs(plan.metadata.timestampQpc, qpcFrequency);
    plan.shouldCapture = !ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(
        sharedMemory, "Vulkan final output", timestampUs, state.cadenceGate, clampedVirtualLead, estimatedIntervalUs,
        ce::capture_policy::kFinalOutputCfrPublicationHeadroomPermille);
    return plan;
}
