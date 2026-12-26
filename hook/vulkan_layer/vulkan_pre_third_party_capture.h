#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "common/ipc/shared_defs_detail/dlss_frame_generation_policy.h"
#include "common/overlay/third_party_capture_policy.h"
#include "vulkan_pre_third_party_capture_state.h"

struct SharedMemoryLayout;
struct OverlayConfig;

// Excluding third-party injected overlays (RTSS, Steam, Discord, EOS, ...) from
// injected captures when the layer sits BELOW them.
//
// Below an overlay layer, the overlay's own `vkQueuePresentKHR` runs first and
// submits its draw through `next->vkQueueSubmit`/`vkQueueSubmit2`, which lands in
// CE's submit hooks. Capturing the swapchain image there - before that submit is
// forwarded - reads the frame the game rendered, with no overlay on it, and the
// record of that capture makes `Capture_vkQueuePresentKHR` skip its own
// polluted copy.
//
// Vulkan correctness: a binary semaphore may be waited on exactly once, so the
// moment the pre-overlay capture waits on the overlay submit's binary wait
// semaphores, the overlay submit itself has to wait on the semaphore the capture
// signals instead. Everything in this header that can be decided without a
// driver call lives here so it can be tested (`tests/test_vulkan_pre_third_party_capture.cpp`).

namespace ce::vulkan_pre_third_party {

// The interception runs on the submit path of every Vulkan application, so the
// submit-side tables are fixed-capacity too and nothing grows without bound.
inline constexpr uint32_t kMaxSubmitCommandBuffers = 16;
inline constexpr uint32_t kMaxSubmitWaits = 8;
// Real batches are a handful of submits. A larger one is forwarded exactly as the
// application wrote it - the status-quo capture then runs at the present site.
inline constexpr uint32_t kMaxSubmitBatch = 8;

// ---------------------------------------------------------------------------
// Wait-semaphore chaining
// ---------------------------------------------------------------------------

enum class WaitKind : uint8_t {
    kBinary = 0,
    kTimeline = 1,
};

struct SubmitWaitChainPlan {
    bool rewrite = false;
    VkSemaphore gate = VK_NULL_HANDLE;
};

// `cleanCaptureConsumedOriginals` is true once CE's pre-overlay work has waited
// on this submit's binary wait semaphores and signals `gate` afterwards.
constexpr SubmitWaitChainPlan PlanSubmitWaitChain(bool cleanCaptureConsumedOriginals, VkSemaphore gate) {
    SubmitWaitChainPlan plan{};
    if (!cleanCaptureConsumedOriginals || gate == VK_NULL_HANDLE)
        return plan;
    plan.rewrite = true;
    plan.gate = gate;
    return plan;
}

// The rewritten list is the gate followed by every timeline wait, kept in the
// submit's original order with its value and stage mask untouched.
constexpr uint32_t RewrittenWaitCount(const SubmitWaitChainPlan& plan, const WaitKind* kinds, uint32_t kindCount) {
    if (!plan.rewrite)
        return kindCount;
    uint32_t count = 1;
    for (uint32_t i = 0; i < kindCount; ++i) {
        if (kinds[i] == WaitKind::kTimeline)
            ++count;
    }
    return count;
}

// Returns the number of semaphores written, or 0 when `outCapacity` is too
// small - a caller that cannot hold the rewritten list must forward the submit
// untouched rather than partially rewritten.
inline uint32_t BuildRewrittenWaits(const SubmitWaitChainPlan& plan, const WaitKind* kinds,
                                    const VkSemaphore* semaphores, uint32_t kindCount, VkSemaphore* out,
                                    uint32_t outCapacity) {
    const uint32_t needed = RewrittenWaitCount(plan, kinds, kindCount);
    if (!out || outCapacity < needed)
        return 0;
    if (!plan.rewrite) {
        for (uint32_t i = 0; i < kindCount; ++i)
            out[i] = semaphores[i];
        return kindCount;
    }
    uint32_t written = 1;
    out[0] = plan.gate;
    for (uint32_t i = 0; i < kindCount; ++i) {
        if (kinds[i] == WaitKind::kTimeline)
            out[written++] = semaphores[i];
    }
    return written;
}

// The one submit of a batch the rewritten list may touch.
//
// A vkQueueSubmit batch can carry several submits, each with its own wait
// semaphores. The clean capture waits on exactly one set of them, and a binary
// semaphore may be waited on exactly once more - by the gate that replaces the
// set it consumed. Rewriting a second submit's waits would put two waits on the
// same gate, which is a validation error and, on a driver that tolerates it,
// lets that submit run before the capture finished. So: consume the waits of the
// FIRST submit that carries any, and leave every other submit's wait list
// exactly as the application wrote it.
struct SubmitRewriteTarget {
    bool found = false;
    uint32_t index = 0;
};

// `waitCounts[i]` is submit i's wait-semaphore count.
constexpr SubmitRewriteTarget ChooseRewriteTarget(const uint32_t* waitCounts, uint32_t submitCount) {
    SubmitRewriteTarget target{};
    if (!waitCounts)
        return target;
    for (uint32_t i = 0; i < submitCount; ++i) {
        if (waitCounts[i] == 0)
            continue;
        target.found = true;
        target.index = i;
        return target;
    }
    return target;
}

// The chaining plan for submit `index` of the batch: rewritten for the consumed
// submit, untouched for every other one.
constexpr SubmitWaitChainPlan PlanSubmitWaitChainAt(const SubmitRewriteTarget& target, uint32_t index,
                                                    VkSemaphore gate) {
    return PlanSubmitWaitChain(target.found && target.index == index, gate);
}

// ---------------------------------------------------------------------------
// What the trigger at the overlay's submit turns into
// ---------------------------------------------------------------------------

struct PreCaptureWork {
    bool sharpen = false;
    bool videoCapture = false;
    bool screenshot = false;
    // Video demand is settled for this frame: captured here, throttled, or
    // skipped by cadence. Either way the present site must not copy this
    // already-overlaid frame.
    bool videoSettled = false;

    constexpr bool AnyGpuWork() const {
        return sharpen || videoCapture || screenshot;
    }
};

constexpr PreCaptureWork PlanPreCaptureWork(const ce::third_party_capture::PreOverlayTriggerPlan& trigger,
                                            bool cadenceSkipVideo, bool captureThrottled) {
    PreCaptureWork work{};
    work.videoSettled = trigger.triggerVideoCapture;
    work.videoCapture = trigger.triggerVideoCapture && !cadenceSkipVideo && !captureThrottled;
    work.screenshot = trigger.triggerScreenshot && !captureThrottled;
    // The filter only exists so the recorded frame matches what the present site
    // would have produced, so it runs only when a capture consumes its result.
    work.sharpen = trigger.triggerPostProcessBeforeCapture && (work.videoCapture || work.screenshot);
    return work;
}

// ---------------------------------------------------------------------------
// A generated final output is metered at the present, but captured here
// ---------------------------------------------------------------------------

// Whether the frame this third-party overlay submit draws into is a generated
// final output (DLSS-FG, or a metered VkSetPresentConfigNV batch), and with which
// generation factor.
//
// The pre-overlay capture runs BEFORE the present that owns the output, so it has
// to recognise the output without the present's chain: a metered batch whose
// cursor still has presents left, and the live Streamline publication, are the two
// inputs that decide it. Recognising it is what lets the capture carry the
// output's `FrameCaptureMetadata` and consume its virtual ordinal at the submit
// site, instead of dropping both on a frame the present no longer captures.
struct FinalOutputFrame {
    bool generatedOutput = false;
    // A metered batch is in flight for this frame. The batch cursor itself stays
    // owned by the present - only it knows when a new batch starts.
    bool meteredOutput = false;
    int multiplier = 2;
};

constexpr FinalOutputFrame ResolveFinalOutputFrame(bool sharedDlssFgActive, int sharedDlssFgMultiplier,
                                                   uint32_t meteredBatchSize, uint32_t meteredPresentsRemaining) {
    FinalOutputFrame frame{};
    frame.meteredOutput = meteredPresentsRemaining != 0;
    frame.generatedOutput = sharedDlssFgActive || frame.meteredOutput;
    const int factor = sharedDlssFgActive ? sharedDlssFgMultiplier : static_cast<int>(meteredBatchSize);
    frame.multiplier = (std::min)((std::max)(factor, 2), kMaxDLSSFGMultiplier);
    return frame;
}

// ---------------------------------------------------------------------------
// Layer entry points (vulkan_pre_third_party_capture.cpp / _submit.cpp)
// ---------------------------------------------------------------------------

// One rewritten submit list, alive for the duration of one hook call. Empty and
// `active == false` whenever nothing has to change, which is the steady state.
struct SubmitRewrite {
    bool active = false;
    std::vector<VkSubmitInfo> submits;
    std::vector<VkSubmitInfo2> submits2;
    std::vector<std::vector<VkSemaphore>> waitSemaphores;
    std::vector<std::vector<VkPipelineStageFlags>> waitStages;
    std::vector<std::vector<VkSemaphoreSubmitInfo>> waitInfos;
    const VkSubmitInfo* pSubmits = nullptr;
    const VkSubmitInfo2* pSubmits2 = nullptr;
};

// Publishes whether any exclusion is configured at all, from wherever the live
// overlay config is already in hand: the present site every frame, and again from
// the overlay's own submit so a config change cannot be one frame stale.
void NoteCaptureExclusionConfigured(SharedMemoryLayout* sharedMemory, bool captureIncludeThirdPartyOverlays,
                                    bool screenshotIncludeThirdPartyOverlays);

// True while the user asked for third-party overlays to be kept out of either
// capture kind - i.e. while this whole feature can do anything at all.
//
// One relaxed load, and the only gate every per-frame interception needs: a
// recording or a screenshot requested on frame N must be honoured by the overlay
// submit of the very same frame, which runs BEFORE that frame's present. The
// per-frame demand itself is therefore evaluated live at that submit, never read
// from a value the previous present published.
bool ExclusionConfigured();

// Called from Capture_vkQueueSubmit / Submit2 / Submit2KHR before forwarding.
// `callerAddress` is the return address captured in the hook itself.
void PrepareSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, const void* callerAddress,
                   SubmitRewrite* out);
void PrepareSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, const void* callerAddress,
                    SubmitRewrite* out);

// Present site, single swapchain: hands over the frame state of
// `(swapchain, imageIndex)` and drops it. `pendingScreenshotRequestId` is this
// present's pending request.
ce::third_party_capture::PresentSitePlan TakePresentPlan(VkSwapchainKHR swapchain, uint32_t imageIndex,
                                                         bool isRecording, bool screenshotRequested,
                                                         uint64_t pendingScreenshotRequestId);

// The whole present-site consultation, one line at the call site: publishes
// whether an exclusion is configured, resolves the presented swapchain images,
// and lets `PlanPresentSite` decide against what `mainSwapchain`, the one the
// capture reads (an index into `pPresentInfo`), already accumulated. Taking a state is the per-image reset - nothing it held survives
// into that image's next frame. Every swapchain in `pPresentInfo` is reset, so a
// second swapchain neither keeps an entry nor leaves its acquire FIFO saturated.
// Defined in vulkan_pre_third_party_capture.cpp because it reads `OverlayConfig`.
ce::third_party_capture::PresentSitePlan BeginVulkanPresent(SharedMemoryLayout* sharedMemory,
                                                            const VkPresentInfoKHR* pPresentInfo,
                                                            uint32_t mainSwapchain, const OverlayConfig& overlayConfig,
                                                            bool videoCaptureRequested, bool screenshotRequested,
                                                            uint64_t pendingScreenshotRequestId);

// The same reset, for a present this process is not capturing.
//
// A present ends an acquisition whether or not CE is active in the process: the
// image went to the WSI, so it is no longer "acquired and not yet presented". An
// application that alt-tabs out of capture eligibility keeps acquiring and
// presenting, and without this the FIFO they feed only ever grows - the first
// overlay submit after the resume then resolves the head of the FIFO, an image
// presented minutes ago. Zero-lock in the steady state, exactly like the capture
// path.
void NotePresentedWithoutCapture(const VkPresentInfoKHR* pPresentInfo);

bool HasTrackedFrameStates();

// Tracker notifications. The object-creation ones (swapchain, image view,
// framebuffer) are recorded unconditionally: they run at swapchain init and on
// resize, never per frame, and a gate on demand there would lose the objects the
// first frame of a recording resolves against. The per-frame ones are no-ops
// while `ExclusionConfigured()` is false.
void NoteSwapchainCreated(VkDevice device, VkSwapchainKHR swapchain, const VkImage* images, uint32_t imageCount);
void NoteSwapchainDestroyed(VkDevice device, VkSwapchainKHR swapchain);
void NoteDeviceDestroyed(VkDevice device);
void NoteAcquired(VkSwapchainKHR swapchain, uint32_t imageIndex);
void NoteImageViewCreated(VkImageView view, VkImage image);
void NoteImageViewDestroyed(VkImageView view);
void NoteFramebufferCreated(VkFramebuffer framebuffer, const VkImageView* views, uint32_t viewCount);
void NoteFramebufferDestroyed(VkFramebuffer framebuffer);
void NoteRenderPassBegin(VkCommandBuffer commandBuffer, VkFramebuffer framebuffer);
void NoteRenderTargetBoundToViews(VkCommandBuffer commandBuffer, const VkImageView* views, uint32_t viewCount);
void NoteCommandBufferReset(VkCommandBuffer commandBuffer);
void NoteCommandBuffersFreed(const VkCommandBuffer* commandBuffers, uint32_t count);

}  // namespace ce::vulkan_pre_third_party
