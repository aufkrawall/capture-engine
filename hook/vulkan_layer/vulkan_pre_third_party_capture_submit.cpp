#include "vulkan_pre_third_party_capture.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "common/logging/log_meter.h"
#include "hook/capture/screenshot_hook.h"
#include "hook/overlay/overlay_compat.h"
#include "vulkan_held_clean_frame.h"
#include "vulkan_layer_internal.h"
#include "vulkan_pre_third_party_capture_gates.h"
#include "vulkan_pre_third_party_capture_internal.h"

// vkQueueSubmit / vkQueueSubmit2 / vkQueueSubmit2KHR interception, and the
// semaphore chain that keeps the clean capture legal.
//
// A binary semaphore may be waited on exactly once. The clean capture therefore
// consumes the overlay submit's own wait semaphores and signals a gate; the
// overlay's submit is then forwarded waiting on that gate instead of on its
// original waits, so nothing is waited on twice and the overlay still sees the
// finished frame it would have drawn into.
//
// A batch can carry several submits. Only the one submit whose waits the capture
// actually consumed is rewritten - see `ChooseRewriteTarget`.
//
// `layer_ipc.cpp` publishes the layer's shutdown state; a capture started while
// the host is going away would submit into a queue nobody drains.
extern std::atomic<bool> g_ShuttingDown;

namespace ce::vulkan_pre_third_party {

namespace {

struct WaitGather {
    VkSemaphore semaphores[kMaxSubmitWaits] = {};
    WaitKind kinds[kMaxSubmitWaits] = {};
    uint32_t count = 0;
};

// The gate semaphores the clean capture signals and the overlay submit then waits
// on, one per (device, swapchain, image). Reuse is legitimate for the same reason
// CaptureFrame reuses its own: the application cannot acquire an image again
// until the present that consumed the previous wait has executed.
std::mutex g_GateMutex;
GateSemaphoreTable g_Gates;

bool HasTimelineWaitNode(const void* pNext) {
    for (const auto* node = static_cast<const VkBaseInStructure*>(pNext); node; node = node->pNext) {
        if (node->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO
#ifdef VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR
            || node->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR
#endif
        ) {
            return true;
        }
    }
    return false;
}

// A timeline wait carries a value positionally inside
// VkTimelineSemaphoreSubmitInfo, so replacing the wait array would mean
// rebuilding that chain too. The submit is forwarded untouched instead and the
// present site keeps its status-quo capture - never a wrong capture, only one
// with the overlay on it.
bool GatherWaits(const VkSubmitInfo& submit, WaitGather& out) {
    if (submit.waitSemaphoreCount == 0)
        return true;
    if (!submit.pWaitSemaphores || submit.waitSemaphoreCount > kMaxSubmitWaits)
        return false;
    if (HasTimelineWaitNode(submit.pNext))
        return false;
    for (uint32_t i = 0; i < submit.waitSemaphoreCount; ++i) {
        const VkSemaphore semaphore = submit.pWaitSemaphores[i];
        if (semaphore == VK_NULL_HANDLE)
            return false;
        bool duplicate = false;
        for (uint32_t seen = 0; seen < out.count; ++seen) {
            if (out.semaphores[seen] == semaphore) {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            continue;
        if (out.count >= kMaxSubmitWaits)
            return false;
        out.semaphores[out.count] = semaphore;
        out.kinds[out.count] = WaitKind::kBinary;
        ++out.count;
    }
    return true;
}

bool GatherWaits2(const VkSubmitInfo2& submit, WaitGather& out) {
    if (submit.waitSemaphoreInfoCount == 0)
        return true;
    if (!submit.pWaitSemaphoreInfos || submit.waitSemaphoreInfoCount > kMaxSubmitWaits)
        return false;
    if (HasTimelineWaitNode(submit.pNext))
        return false;
    for (uint32_t i = 0; i < submit.waitSemaphoreInfoCount; ++i) {
        const VkSemaphoreSubmitInfo& info = submit.pWaitSemaphoreInfos[i];
        // Binary waits always carry value 0; anything else is a timeline wait.
        if (info.value != 0 || info.semaphore == VK_NULL_HANDLE)
            return false;
        bool duplicate = false;
        for (uint32_t seen = 0; seen < out.count; ++seen) {
            if (out.semaphores[seen] == info.semaphore) {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            continue;
        if (out.count >= kMaxSubmitWaits)
            return false;
        out.semaphores[out.count] = info.semaphore;
        out.kinds[out.count] = WaitKind::kBinary;
        ++out.count;
    }
    return true;
}

// The gate of `(device, swapchain, imageIndex)`, created on first use.
//
// The driver call is made OUTSIDE the table lock: every device's first overlay
// frame needs a semaphore, and holding one process-wide mutex across
// vkCreateSemaphore would serialize them behind whichever device is slowest.
VkSemaphore EnsureGateSemaphore(VkDevice device, VkSwapchainKHR swapchain, uint32_t imageIndex,
                                uint32_t imageCount) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkCreateSemaphore)
        return VK_NULL_HANDLE;
    if (imageCount == 0 || imageCount > kMaxSwapchainImages || imageIndex >= imageCount)
        return VK_NULL_HANDLE;

    {
        std::lock_guard<std::mutex> lock(g_GateMutex);
        if (const VkSemaphore existing = g_Gates.Peek(device, swapchain, imageIndex))
            return existing;
    }

    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore created = VK_NULL_HANDLE;
    if (disp->fp_vkCreateSemaphore(device, &info, nullptr, &created) != VK_SUCCESS)
        return VK_NULL_HANDLE;

    VkSemaphore gate = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_GateMutex);
        gate = g_Gates.Publish(device, swapchain, imageIndex, created);
    }
    // Lost the race to another thread: the gate the table now holds is the one
    // that gets waited on, so this one has no owner left.
    if (gate != created && disp->fp_vkDestroySemaphore)
        disp->fp_vkDestroySemaphore(device, created, nullptr);
    return gate;
}

// The whole clean capture, chained onto the overlay submit's own binary wait
// semaphores. Returns the semaphore the overlay submit must wait on instead of
// the waits consumed above, or VK_NULL_HANDLE when nothing was consumed.
VkSemaphore RunPreOverlayWork(VkQueue queue, const void* callerAddress, const WaitGather& waits,
                              const VkCommandBuffer* commandBuffers, uint32_t commandBufferCount) {
    VulkanLayerState& state = VulkanLayerState::Get();
    const VkDevice device = state.GetVkDeviceFromQueue(queue);
    if (device == VK_NULL_HANDLE || waits.count == 0)
        return VK_NULL_HANDLE;

    char callerPath[MAX_PATH] = {};
    if (!ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(callerAddress, callerPath,
                                                                         sizeof(callerPath))) {
        return VK_NULL_HANDLE;
    }

    // Live demand, never the value the last present published. The overlay's
    // submit for frame N runs BEFORE frame N presents, so a recording that starts
    // on frame N - or a screenshot requested during it - has to be honoured right
    // here, or frame N is captured with the overlay already on it. This is the
    // rare path: the caller is a third-party overlay module and the user asked
    // for this exclusion, so two atomic loads and a seqlock copy are affordable.
    SharedMemoryLayout* shm = g_IPCClient.GetSharedMem();
    if (!shm)
        return VK_NULL_HANDLE;
    const OverlayConfig overlayConfig = shm->ReadOverlayConfig();
    NoteCaptureExclusionConfigured(shm, overlayConfig.captureIncludeThirdPartyOverlays,
                                   overlayConfig.screenshotIncludeThirdPartyOverlays);
    const bool recording = shm->runtimeState.IsInjectVideoCaptureRequested();
    const uint64_t requestId = GetPendingScreenshotRequestId(shm);
    const ce::third_party_capture::CaptureExclusionDemand demand = ce::third_party_capture::EvaluateDemand(
        recording, recording, overlayConfig.captureIncludeThirdPartyOverlays, requestId != 0,
        overlayConfig.screenshotIncludeThirdPartyOverlays);
    if (!demand.AnyNeeded())
        return VK_NULL_HANDLE;

    SwapchainImageTarget target;
    {
        std::lock_guard<std::mutex> lock(detail::g_StateMutex);
        target = detail::g_Tracker.ResolveSubmitTarget(device, commandBuffers, commandBufferCount);
    }
    if (!target.resolved)
        return VK_NULL_HANDLE;

    SwapchainData* sd = state.GetSwapchainData(target.swapchain);
    if (!sd || target.imageIndex >= sd->imageCount || target.imageIndex >= sd->images.size() ||
        sd->images[target.imageIndex] == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }

    ce::third_party_capture::FrameCaptureState frameState;
    {
        std::lock_guard<std::mutex> lock(detail::g_StateMutex);
        if (const ce::third_party_capture::FrameCaptureState* existing =
                detail::g_FrameStates.Peek(target.swapchain, target.imageIndex)) {
            frameState = *existing;
        }
    }

    const ce::third_party_capture::PreOverlayTriggerPlan trigger = ce::third_party_capture::PlanPreOverlayTrigger(
        demand, frameState, requestId, true, g_InPresentHook, g_ShuttingDown.load(std::memory_order_acquire));
    if (!trigger.AnyWork())
        return VK_NULL_HANDLE;

    const bool throttled = shm->throttleCapture.load(std::memory_order_acquire);
    const bool cadenceSkip = trigger.triggerVideoCapture && ShouldSkipCaptureForTargetCadence(shm, "Vulkan");
    const PreCaptureWork work = PlanPreCaptureWork(trigger, cadenceSkip, throttled);
    if (!work.AnyGpuWork() && !work.videoSettled)
        return VK_NULL_HANDLE;

    const VkImage image = sd->images[target.imageIndex];
    const VkSemaphore* stageWaits = waits.semaphores;
    uint32_t stageWaitCount = waits.count;
    VkSemaphore stageSignal = VK_NULL_HANDLE;
    bool postProcessApplied = false;
    // Declared in the enclosing scope on purpose: `stageWaits` points at them, and
    // a pointer into a dead inner scope would be read by the next stage.
    VkSemaphore sharpenDone = VK_NULL_HANDLE;
    VkSemaphore captureDone = VK_NULL_HANDLE;
    VkSemaphore screenshotGate = VK_NULL_HANDLE;
    VkSemaphore holdDone = VK_NULL_HANDLE;

    if (work.sharpen) {
        if (SharpenPresentedFrame(sd->device, sd->swapchain, queue, image, target.imageIndex, sd->format,
                                  sd->colorSpace, sd->extent, sd->imageCount, sd->images.data(), stageWaits,
                                  stageWaitCount, &sharpenDone) &&
            sharpenDone != VK_NULL_HANDLE) {
            stageWaits = &sharpenDone;
            stageWaitCount = 1;
            stageSignal = sharpenDone;
            postProcessApplied = true;
        }
    }

    bool videoCaptured = false;
    // A generated final output is metered against the PRESENT that owns it, but
    // this submit runs before that present - so the metadata the capture has to
    // carry is planned here, against the same per-swapchain state and cadence gate
    // the present uses. Advancing the recording clock here is also what tells the
    // present this output's virtual ordinal is already spent.
    VulkanFinalOutputCapturePlan finalOutputPlan;
    FinalOutputFrame finalOutput;
    float finalOutputFps = 0.0f;
    bool finalOutputPlanned = false;
    const FrameCaptureMetadata* captureMetadata = nullptr;
    bool cadenceAllowsCapture = true;
    if (work.videoCapture) {
        const ce::dlss_fg_publication::Snapshot dlssFg = ReadSharedFinalOutputPublication(shm);
        finalOutput = ResolveFinalOutputFrame(dlssFg.active, dlssFg.multiplier,
                                              sd->finalOutputMeteredBatchSize.load(std::memory_order_acquire),
                                              sd->finalOutputMeteredPresentsRemaining.load(std::memory_order_acquire));
        if (finalOutput.generatedOutput) {
            finalOutputFps = ObservedFinalOutputFps(sd->device, finalOutput.multiplier);
            finalOutputPlan = PlanVulkanFinalOutputCapture(sd->finalOutputCapture, shm, finalOutputFps, false,
                                                          finalOutput.meteredOutput);
            // The plan owns the output even when it then loses cadence: only a
            // plan that failed to take the clock leaves the ordinal to the present.
            finalOutputPlanned = finalOutputPlan.consumedOrdinal;
            captureMetadata = &finalOutputPlan.metadata;
            cadenceAllowsCapture = finalOutputPlan.shouldCapture;
        }
    }
    const bool videoWanted = work.videoCapture && cadenceAllowsCapture;

    // CE's own overlay belongs in the clean copy too (capture_/screenshot_include_overlay), but it is drawn at this
    // frame's present, after this submit: the frame waits in a holder that overlay pass draws onto as well, and the
    // present reads it (vulkan_held_clean_frame.h). Whatever cannot be held is copied here as before - clean, without
    // CE's overlay, never lost.
    ce::vulkan_held_clean_frame::HoldInputs holdInputs;
    holdInputs.videoCapture = videoWanted;
    holdInputs.screenshot = work.screenshot;
    holdInputs.overlayShown = overlayConfig.showOverlay;
    holdInputs.videoIncludesCeOverlay = overlayConfig.captureIncludeOverlay;
    holdInputs.screenshotIncludesCeOverlay = overlayConfig.screenshotIncludeOverlay;
    holdInputs.submitQueueIsPresentQueue = ce::vulkan_held_clean_frame::IsPresentQueue(*sd, queue);
    holdInputs.presentQueueSupportsGraphics = state.QueueSupportsGraphics(queue);
    const ce::vulkan_held_clean_frame::HoldPlan holdPlan = ce::vulkan_held_clean_frame::PlanHold(holdInputs);
    bool held = false;
    const char* holdFailure = nullptr;
    if (holdPlan.Any()) {
        ce::vulkan_held_clean_frame::HeldConsumers consumers;
        consumers.plan = holdPlan;
        consumers.screenshotRequestId = holdPlan.screenshot ? requestId : 0;
        consumers.metadata = holdPlan.video ? captureMetadata : nullptr;
        if (ce::vulkan_held_clean_frame::Hold(*sd, queue, target.imageIndex, stageWaits, stageWaitCount, consumers,
                                              &holdDone, &holdFailure) &&
            holdDone != VK_NULL_HANDLE) {
            stageWaits = &holdDone;
            stageWaitCount = 1;
            stageSignal = holdDone;
            held = true;
        }
    }
    const bool videoHeld = held && holdPlan.video;
    const bool screenshotHeld = held && holdPlan.screenshot;

    videoCaptured = videoHeld;
    if (videoWanted && !videoHeld) {
        bool captureStateMissing = false;
        if (CaptureFrame(sd->device, sd->swapchain, queue, image, target.imageIndex, stageWaits, stageWaitCount,
                         &captureDone, &captureStateMissing, captureMetadata) &&
            captureDone != VK_NULL_HANDLE) {
            stageWaits = &captureDone;
            stageWaitCount = 1;
            stageSignal = captureDone;
            videoCaptured = true;
        }
    }
    if (finalOutputPlanned) {
        sd->preOverlayFinalOutputPlanned.store(true, std::memory_order_release);
        if (videoCaptured)
            LogCapturedFinalOutput(sd->finalOutputCapture, finalOutputPlan.metadata, finalOutputPlan,
                                   finalOutputFps, finalOutput.multiplier);
    }

    bool screenshotTaken = screenshotHeld;
    if (work.screenshot && !screenshotHeld) {
        screenshotGate = EnsureGateSemaphore(sd->device, sd->swapchain, target.imageIndex, sd->imageCount);
        DeviceDispatch* vkDisp = state.GetDeviceDispatch(sd->device);
        if (screenshotGate != VK_NULL_HANDLE && vkDisp) {
            // The readback consumes the waits it is given and signals the gate,
            // so the downstream overlay submit can never wait on a binary
            // semaphore this call already consumed.
            if (TakeVulkanScreenshot(vkDisp, sd->device, queue, image, sd->extent.width, sd->extent.height,
                                     sd->format, sd->colorSpace, stageWaits, stageWaitCount, shm, requestId,
                                     screenshotGate)) {
                stageWaits = &screenshotGate;
                stageWaitCount = 1;
                stageSignal = screenshotGate;
                screenshotTaken = true;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(detail::g_StateMutex);
        ce::third_party_capture::FrameCaptureState* stored =
            detail::g_FrameStates.ForImage(target.swapchain, target.imageIndex);
        if (stored) {
            ce::third_party_capture::FrameCaptureState next = *stored;
            if (postProcessApplied)
                ce::third_party_capture::NotePreThirdPartyPostProcessApplied(next);
            if (videoCaptured || work.videoSettled)
                ce::third_party_capture::NotePreThirdPartyVideoCaptured(next);
            if (screenshotTaken)
                ce::third_party_capture::NotePreThirdPartyScreenshotCaptured(next, requestId);
            if (!postProcessApplied && !videoCaptured && !work.videoSettled && !screenshotTaken)
                ce::third_party_capture::NoteThirdPartyOverlayObserved(next);
            *stored = next;
        }
        detail::g_TrackedFrameStates.store(detail::g_FrameStates.TrackedCount(), std::memory_order_relaxed);
    }

    static ce::log_meter::ChangeGate s_triggerGate;
    const uint32_t stageFlags = (videoCaptured ? 1u : 0u) | (screenshotTaken ? 2u : 0u) |
                                (postProcessApplied ? 4u : 0u) | (work.videoSettled ? 8u : 0u) |
                                (finalOutputPlanned ? 16u : 0u) | (held ? 32u : 0u) |
                                (holdPlan.Any() && !held ? 64u : 0u);
    const ce::log_meter::ChangeGate::Verdict verdict =
        s_triggerGate.Observe(ce::log_meter::FieldKey(target.swapchain, target.imageIndex, stageFlags));
    if (verdict) {
        const ce::log_meter::SuppressedNote note(verdict.suppressed);
        // A non-dispatchable handle is 64 bits wide in a 32-bit process too: logged as an integer, never as %p.
#if (VK_USE_64_BIT_PTR_DEFINES == 1)
        const unsigned long long swapchainForLog = reinterpret_cast<uintptr_t>(target.swapchain);
#else
        const unsigned long long swapchainForLog = target.swapchain;
#endif
        LayerLog(
            "Vulkan Layer: clean pre-overlay capture swapchain 0x%llx image %u (video=%d screenshot=%d sharpen=%d "
            "cadenceSkip=%d throttled=%d finalOutput=%d virtualLeadUs=%lld heldForCeOverlay=%d%s%s caller=%s)%s",
            swapchainForLog, target.imageIndex, videoCaptured ? 1 : 0, screenshotTaken ? 1 : 0,
            postProcessApplied ? 1 : 0, cadenceSkip ? 1 : 0, throttled ? 1 : 0, finalOutputPlanned ? 1 : 0,
            static_cast<long long>(finalOutputPlan.virtualLeadUs), held ? 1 : 0,
            holdFailure ? " - not held, without CE's overlay: " : "", holdFailure ? holdFailure : "",
            callerPath[0] ? callerPath : "third-party overlay", note.c_str());
    }

    return stageSignal;
}

// The stage the submit itself declared for `semaphore`. A retained timeline wait
// keeps it; the replacement gate speaks for everything it replaced, so it takes
// the whole pipeline.
VkPipelineStageFlags DeclaredWaitStage(const VkSubmitInfo& submit, VkSemaphore semaphore, bool isGate) {
    if (isGate || !submit.pWaitSemaphores || !submit.pWaitDstStageMask)
        return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    for (uint32_t i = 0; i < submit.waitSemaphoreCount; ++i) {
        if (submit.pWaitSemaphores[i] == semaphore)
            return submit.pWaitDstStageMask[i];
    }
    return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
}

void RewriteSubmits(const VkSubmitInfo* pSubmits, uint32_t submitCount, const SubmitRewriteTarget& target,
                    VkSemaphore gate, SubmitRewrite* out) {
    out->submits.assign(pSubmits, pSubmits + submitCount);
    out->waitSemaphores.resize(submitCount);
    out->waitStages.resize(submitCount);
    for (uint32_t i = 0; i < submitCount; ++i) {
        const SubmitWaitChainPlan plan = PlanSubmitWaitChainAt(target, i, gate);
        if (!plan.rewrite)
            continue;  // untouched: nothing consumed this submit's waits
        const VkSubmitInfo& source = pSubmits[i];
        WaitGather local;
        GatherWaits(source, local);
        std::vector<VkSemaphore>& waits = out->waitSemaphores[i];
        std::vector<VkPipelineStageFlags>& stages = out->waitStages[i];
        waits.assign((std::max)(RewrittenWaitCount(plan, local.kinds, local.count), 1u), VK_NULL_HANDLE);
        const uint32_t written = BuildRewrittenWaits(plan, local.kinds, local.semaphores, local.count, waits.data(),
                                                    static_cast<uint32_t>(waits.size()));
        if (written == 0)
            continue;  // cannot hold the rewritten list: forward this submit untouched
        waits.resize(written);
        stages.resize(written);
        for (uint32_t slot = 0; slot < written; ++slot)
            stages[slot] = DeclaredWaitStage(source, waits[slot], slot == 0);
        out->submits[i].waitSemaphoreCount = written;
        out->submits[i].pWaitSemaphores = waits.data();
        out->submits[i].pWaitDstStageMask = stages.data();
    }
    out->pSubmits = out->submits.data();
    out->active = target.found;
}

void RewriteSubmits2(const VkSubmitInfo2* pSubmits, uint32_t submitCount, const SubmitRewriteTarget& target,
                     VkSemaphore gate, SubmitRewrite* out) {
    out->submits2.assign(pSubmits, pSubmits + submitCount);
    out->waitInfos.resize(submitCount);
    for (uint32_t i = 0; i < submitCount; ++i) {
        const SubmitWaitChainPlan plan = PlanSubmitWaitChainAt(target, i, gate);
        if (!plan.rewrite)
            continue;  // untouched: nothing consumed this submit's waits
        std::vector<VkSemaphoreSubmitInfo>& waits = out->waitInfos[i];
        WaitGather local;
        GatherWaits2(pSubmits[i], local);
        std::vector<VkSemaphore> semaphores((std::max)(RewrittenWaitCount(plan, local.kinds, local.count), 1u),
                                            VK_NULL_HANDLE);
        const uint32_t written = BuildRewrittenWaits(plan, local.kinds, local.semaphores, local.count,
                                                     semaphores.data(), static_cast<uint32_t>(semaphores.size()));
        if (written == 0)
            continue;  // cannot hold the rewritten list: forward this submit untouched
        semaphores.resize(written);
        waits.resize(written);
        for (uint32_t slot = 0; slot < written; ++slot) {
            waits[slot] = VkSemaphoreSubmitInfo{};
            waits[slot].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            waits[slot].semaphore = semaphores[slot];
            waits[slot].value = 0;
            waits[slot].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            waits[slot].deviceIndex = 0;
        }
        out->submits2[i].waitSemaphoreInfoCount = written;
        out->submits2[i].pWaitSemaphoreInfos = waits.data();
    }
    out->pSubmits2 = out->submits2.data();
    out->active = target.found;
}

// The waits a batch offers to the clean capture: the first submit that carries
// any, and nothing from the rest.
bool GatherConsumedWaits(const VkSubmitInfo* pSubmits, const SubmitRewriteTarget& target, WaitGather* out) {
    if (!out || !target.found)
        return false;
    *out = WaitGather{};
    return GatherWaits(pSubmits[target.index], *out) && out->count != 0;
}

bool GatherConsumedWaits2(const VkSubmitInfo2* pSubmits, const SubmitRewriteTarget& target, WaitGather* out) {
    if (!out || !target.found)
        return false;
    *out = WaitGather{};
    return GatherWaits2(pSubmits[target.index], *out) && out->count != 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// Gate semaphore teardown (owned by the submit unit, raised from the tracker's
// swapchain/device lifetime notifications)
// ---------------------------------------------------------------------------

namespace detail {

namespace {

void DestroyGateEntries(DeviceDispatch* disp, const GateSemaphoreTable::Entry* entries, uint32_t entryCount) {
    if (!disp || !disp->fp_vkDestroySemaphore || !entries)
        return;
    for (uint32_t entry = 0; entry < entryCount; ++entry) {
        // The device the entry recorded, never the caller's: a semaphore may only
        // be destroyed on the device that created it.
        for (const VkSemaphore semaphore : entries[entry].semaphores) {
            if (semaphore != VK_NULL_HANDLE)
                disp->fp_vkDestroySemaphore(entries[entry].device, semaphore, nullptr);
        }
    }
}

}  // namespace

void DestroyGateSemaphores(VkDevice device, VkSwapchainKHR swapchain) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    GateSemaphoreTable::Entry doomed;
    {
        std::lock_guard<std::mutex> lock(g_GateMutex);
        if (!g_Gates.TakeSwapchain(device, swapchain, &doomed))
            return;
    }
    DestroyGateEntries(disp, &doomed, 1);
}

void DestroyAllGateSemaphores(VkDevice device) {
    if (device == VK_NULL_HANDLE)
        return;
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    std::vector<GateSemaphoreTable::Entry> doomed;
    {
        std::lock_guard<std::mutex> lock(g_GateMutex);
        // Only this device's entries: another live device's gates are still in
        // use and must survive this teardown.
        g_Gates.TakeDevice(device, &doomed);
    }
    DestroyGateEntries(disp, doomed.data(), static_cast<uint32_t>(doomed.size()));
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Layer entry points
// ---------------------------------------------------------------------------

void PrepareSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, const void* callerAddress,
                   SubmitRewrite* out) {
    if (!out)
        return;
    out->active = false;
    out->pSubmits = nullptr;
    out->pSubmits2 = nullptr;
    // The steady state: one relaxed load, and the application's batch is forwarded
    // as it wrote it. Deliberately not a demand check - a recording starting on
    // this very frame has to be caught at this very submit.
    if (!ExclusionConfigured() || !pSubmits || submitCount == 0 || submitCount > kMaxSubmitBatch)
        return;
    if (!g_LayerState.whitelisted.load(std::memory_order_acquire))
        return;

    uint32_t waitCounts[kMaxSubmitBatch] = {};
    for (uint32_t i = 0; i < submitCount; ++i)
        waitCounts[i] = pSubmits[i].waitSemaphoreCount;
    const SubmitRewriteTarget target = ChooseRewriteTarget(waitCounts, submitCount);
    if (!target.found)
        return;

    WaitGather waits;
    if (!GatherConsumedWaits(pSubmits, target, &waits))
        return;

    VkCommandBuffer commandBuffers[kMaxSubmitCommandBuffers] = {};
    uint32_t commandBufferCount = 0;
    for (uint32_t i = 0; i < submitCount; ++i) {
        if (!pSubmits[i].pCommandBuffers)
            continue;
        for (uint32_t buffer = 0; buffer < pSubmits[i].commandBufferCount; ++buffer) {
            if (commandBufferCount >= kMaxSubmitCommandBuffers)
                break;
            commandBuffers[commandBufferCount++] = pSubmits[i].pCommandBuffers[buffer];
        }
    }

    const VkSemaphore gate = RunPreOverlayWork(queue, callerAddress, waits, commandBuffers, commandBufferCount);
    if (!PlanSubmitWaitChain(gate != VK_NULL_HANDLE, gate).rewrite)
        return;
    RewriteSubmits(pSubmits, submitCount, target, gate, out);
}

void PrepareSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, const void* callerAddress,
                    SubmitRewrite* out) {
    if (!out)
        return;
    out->active = false;
    out->pSubmits = nullptr;
    out->pSubmits2 = nullptr;
    if (!ExclusionConfigured() || !pSubmits || submitCount == 0 || submitCount > kMaxSubmitBatch)
        return;
    if (!g_LayerState.whitelisted.load(std::memory_order_acquire))
        return;

    uint32_t waitCounts[kMaxSubmitBatch] = {};
    for (uint32_t i = 0; i < submitCount; ++i)
        waitCounts[i] = pSubmits[i].waitSemaphoreInfoCount;
    const SubmitRewriteTarget target = ChooseRewriteTarget(waitCounts, submitCount);
    if (!target.found)
        return;

    WaitGather waits;
    if (!GatherConsumedWaits2(pSubmits, target, &waits))
        return;

    VkCommandBuffer commandBuffers[kMaxSubmitCommandBuffers] = {};
    uint32_t commandBufferCount = 0;
    for (uint32_t i = 0; i < submitCount; ++i) {
        if (!pSubmits[i].pCommandBufferInfos)
            continue;
        for (uint32_t buffer = 0; buffer < pSubmits[i].commandBufferInfoCount; ++buffer) {
            if (commandBufferCount >= kMaxSubmitCommandBuffers)
                break;
            commandBuffers[commandBufferCount++] = pSubmits[i].pCommandBufferInfos[buffer].commandBuffer;
        }
    }

    const VkSemaphore gate = RunPreOverlayWork(queue, callerAddress, waits, commandBuffers, commandBufferCount);
    if (!PlanSubmitWaitChain(gate != VK_NULL_HANDLE, gate).rewrite)
        return;
    RewriteSubmits2(pSubmits, submitCount, target, gate, out);
}

}  // namespace ce::vulkan_pre_third_party
