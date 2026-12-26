#include "vulkan_pre_third_party_capture.h"

#include <atomic>
#include <mutex>

#include "vulkan_layer_internal.h"
#include "vulkan_pre_third_party_capture_internal.h"

// The tracker, the per-(swapchain, image) frame-state table, and the present
// site's side of the exclusion: what demand this frame published, what each
// image already accumulated, and the reset that hands it to `PlanPresentSite`.
//
// The submit-path half - the clean capture itself and the semaphore chain that
// keeps it legal - is `vulkan_pre_third_party_capture_submit.cpp`.

namespace ce::vulkan_pre_third_party {

namespace detail {

std::atomic<bool> g_ExclusionConfigured{false};
std::atomic<uint32_t> g_TrackedFrameStates{0};
std::atomic<uint32_t> g_PendingAcquires{0};

std::mutex g_StateMutex;
TargetTracker g_Tracker;
FrameStateRegistry g_FrameStates;

namespace {

// The two counters the present fast path reads. They are derived state, so they
// are republished by the single place that owns the lock rather than by every
// tracker mutation.
void PublishCountersLocked() {
    g_TrackedFrameStates.store(g_FrameStates.TrackedCount(), std::memory_order_relaxed);
    g_PendingAcquires.store(g_Tracker.TotalPendingAcquires(), std::memory_order_relaxed);
}

// Whether a per-frame tracker notification still has to be recorded. The policy
// itself is in the header so the tests drive the same decision this uses.
bool RecordsPerFrameNotification() {
    return RecordsTrackerNotification(TrackerNotification::kPerFrame, ExclusionConfigured());
}

// Whether an object-creation notification has to be recorded: always, by policy.
// A swapchain, its image views and the framebuffers over them exist long before
// the frame a recording starts on, so waiting for anything would lose them.
bool RecordsObjectCreation() {
    return RecordsTrackerNotification(TrackerNotification::kObjectCreated, ExclusionConfigured());
}

}  // namespace

}  // namespace detail

// ---------------------------------------------------------------------------
// Capture exclusion configuration
// ---------------------------------------------------------------------------

void NoteCaptureExclusionConfigured(SharedMemoryLayout* sharedMemory, bool captureIncludeThirdPartyOverlays,
                                    bool screenshotIncludeThirdPartyOverlays) {
    // The only reason the whole feature can do anything. Published from the
    // present site every frame and refreshed from the live config on the overlay
    // submit path, so it can never describe a config that has already changed.
    const bool configured =
        sharedMemory && (!captureIncludeThirdPartyOverlays || !screenshotIncludeThirdPartyOverlays);
    detail::g_ExclusionConfigured.store(configured, std::memory_order_relaxed);
}

bool ExclusionConfigured() {
    return detail::g_ExclusionConfigured.load(std::memory_order_relaxed);
}

bool HasTrackedFrameStates() {
    return detail::g_TrackedFrameStates.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Present site
// ---------------------------------------------------------------------------

namespace {

// The status-quo plan, taken without touching the state at all.
ce::third_party_capture::PresentSitePlan StatusQuoPlan(bool isRecording, bool screenshotRequested,
                                                       uint64_t pendingScreenshotRequestId) {
    return ce::third_party_capture::PlanPresentSite(isRecording, screenshotRequested, pendingScreenshotRequestId,
                                                    ce::third_party_capture::FrameCaptureState{});
}

ce::third_party_capture::PresentSitePlan TakePresentPlanForSwapchains(const VkSwapchainKHR* swapchains,
                                                                     const uint32_t* imageIndices,
                                                                     uint32_t swapchainCount, uint32_t mainSwapchain,
                                                                     bool isRecording,
                                                                     bool screenshotRequested,
                                                                     uint64_t pendingScreenshotRequestId) {
    // Zero-lock fast path: with no accumulated frame state and no acquire in
    // flight there is nothing to reset and nothing to decide.
    if (!swapchains || !imageIndices || swapchainCount == 0 || (!HasTrackedFrameStates() &&
                                                                 !detail::g_PendingAcquires.load(
                                                                     std::memory_order_relaxed))) {
        return StatusQuoPlan(isRecording, screenshotRequested, pendingScreenshotRequestId);
    }

    ce::third_party_capture::PresentSitePlan plan =
        StatusQuoPlan(isRecording, screenshotRequested, pendingScreenshotRequestId);
    {
        std::lock_guard<std::mutex> lock(detail::g_StateMutex);
        for (uint32_t i = 0; i < swapchainCount; ++i) {
            const VkSwapchainKHR swapchain = swapchains[i];
            const uint32_t imageIndex = imageIndices[i];
            // Taking the state IS the per-image reset: the entry is dropped, so
            // nothing it held survives into that image's next frame.
            const ce::third_party_capture::FrameCaptureState frameState =
                detail::g_FrameStates.TakeForPresent(swapchain, imageIndex);
            // The image is being handed to the WSI, so it is no longer acquired.
            // Every swapchain of the present is popped, not just the one the
            // capture reads, so a second swapchain cannot saturate its FIFO.
            detail::g_Tracker.NotePresented(swapchain, imageIndex);
            if (i == mainSwapchain) {
                plan = ce::third_party_capture::PlanPresentSite(isRecording, screenshotRequested,
                                                                pendingScreenshotRequestId, frameState);
            }
        }
        detail::PublishCountersLocked();
    }
    return plan;
}

}  // namespace

ce::third_party_capture::PresentSitePlan TakePresentPlan(VkSwapchainKHR swapchain, uint32_t imageIndex,
                                                         bool isRecording, bool screenshotRequested,
                                                         uint64_t pendingScreenshotRequestId) {
    const VkSwapchainKHR swapchains[1] = {swapchain};
    const uint32_t imageIndices[1] = {imageIndex};
    return TakePresentPlanForSwapchains(swapchains, imageIndices, 1, 0, isRecording, screenshotRequested,
                                        pendingScreenshotRequestId);
}

void NotePresentedWithoutCapture(const VkPresentInfoKHR* pPresentInfo) {
    if (!pPresentInfo || pPresentInfo->swapchainCount == 0 || !pPresentInfo->pSwapchains ||
        !pPresentInfo->pImageIndices) {
        return;
    }
    // The decision is not wanted here, only its side effect: taking the state is
    // the per-image reset, and the image reaching the WSI is what pops it from
    // the acquire FIFO. Skipping it while the application is ineligible left
    // those acquisitions in place for the next recording to read.
    (void)TakePresentPlanForSwapchains(pPresentInfo->pSwapchains, pPresentInfo->pImageIndices,
                                       pPresentInfo->swapchainCount, 0, false, false, 0);
}

ce::third_party_capture::PresentSitePlan BeginVulkanPresent(SharedMemoryLayout* sharedMemory,
                                                            const VkPresentInfoKHR* pPresentInfo,
                                                            uint32_t mainSwapchain, const OverlayConfig& overlayConfig,
                                                            bool videoCaptureRequested, bool screenshotRequested,
                                                            uint64_t pendingScreenshotRequestId) {
    NoteCaptureExclusionConfigured(sharedMemory, overlayConfig.captureIncludeThirdPartyOverlays,
                                   overlayConfig.screenshotIncludeThirdPartyOverlays);
    if (!pPresentInfo || pPresentInfo->swapchainCount == 0 || !pPresentInfo->pSwapchains ||
        !pPresentInfo->pImageIndices) {
        return StatusQuoPlan(videoCaptureRequested, screenshotRequested, pendingScreenshotRequestId);
    }
    return TakePresentPlanForSwapchains(pPresentInfo->pSwapchains, pPresentInfo->pImageIndices,
                                        pPresentInfo->swapchainCount, mainSwapchain, videoCaptureRequested, screenshotRequested,
                                        pendingScreenshotRequestId);
}

// ---------------------------------------------------------------------------
// Tracker notifications
// ---------------------------------------------------------------------------

// Recorded before anything can be active: a swapchain is created once and again
// on every resize, and the images it exposes are what the first frame of a
// recording is resolved against.
void NoteSwapchainCreated(VkDevice device, VkSwapchainKHR swapchain, const VkImage* images, uint32_t imageCount) {
    if (!detail::RecordsObjectCreation())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteSwapchain(device, swapchain, images, imageCount);
    detail::g_FrameStates.ForgetSwapchain(swapchain);
    detail::PublishCountersLocked();
}

void NoteSwapchainDestroyed(VkDevice device, VkSwapchainKHR swapchain) {
    {
        std::lock_guard<std::mutex> lock(detail::g_StateMutex);
        detail::g_Tracker.ForgetSwapchain(swapchain);
        detail::g_FrameStates.ForgetSwapchain(swapchain);
        detail::PublishCountersLocked();
    }
    // After the driver's destroy: that is the only point proving no present of
    // this swapchain is still waiting on one of these.
    detail::DestroyGateSemaphores(device, swapchain);
}

void NoteDeviceDestroyed(VkDevice device) {
    // While the device is still alive, and only for its own gate semaphores.
    detail::DestroyAllGateSemaphores(device);
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    // Only this device's frame states: a process can hold several devices, and
    // wiping the table here left the surviving device's in-flight frames with no
    // accumulated state at all.
    ForgetDeviceFrameStates(detail::g_Tracker, detail::g_FrameStates, device);
    detail::PublishCountersLocked();
}

void NoteAcquired(VkSwapchainKHR swapchain, uint32_t imageIndex) {
    if (!detail::RecordsPerFrameNotification())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteAcquired(swapchain, imageIndex);
    detail::g_PendingAcquires.store(detail::g_Tracker.TotalPendingAcquires(), std::memory_order_relaxed);
}

// Recorded before anything can be active, like the swapchain itself: the views and
// framebuffers over a swapchain's images are built once, right after that
// swapchain is. The tracker keeps only the views of a tracked swapchain image, so
// the table cannot fill with an application's other views.
void NoteImageViewCreated(VkImageView view, VkImage image) {
    if (!detail::RecordsObjectCreation())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteImageViewCreated(view, image);
}

void NoteImageViewDestroyed(VkImageView view) {
    if (!detail::RecordsObjectCreation())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteImageViewDestroyed(view);
}

void NoteFramebufferCreated(VkFramebuffer framebuffer, const VkImageView* views, uint32_t viewCount) {
    if (!detail::RecordsObjectCreation())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteFramebufferCreated(framebuffer, views, viewCount);
}

void NoteFramebufferDestroyed(VkFramebuffer framebuffer) {
    if (!detail::RecordsObjectCreation())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteFramebufferDestroyed(framebuffer);
}

void NoteRenderPassBegin(VkCommandBuffer commandBuffer, VkFramebuffer framebuffer) {
    if (!detail::RecordsPerFrameNotification())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteRenderTargetBound(commandBuffer, framebuffer);
}

void NoteRenderTargetBoundToViews(VkCommandBuffer commandBuffer, const VkImageView* views, uint32_t viewCount) {
    if (!detail::RecordsPerFrameNotification())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteRenderTargetBoundToViews(commandBuffer, views, viewCount);
}

void NoteCommandBufferReset(VkCommandBuffer commandBuffer) {
    if (!detail::RecordsPerFrameNotification())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteCommandBufferReset(commandBuffer);
}

void NoteCommandBuffersFreed(const VkCommandBuffer* commandBuffers, uint32_t count) {
    if (!detail::RecordsPerFrameNotification())
        return;
    std::lock_guard<std::mutex> lock(detail::g_StateMutex);
    detail::g_Tracker.NoteCommandBuffersFreed(commandBuffers, count);
}

}  // namespace ce::vulkan_pre_third_party
