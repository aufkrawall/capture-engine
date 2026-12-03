#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <cstdint>

#include "vulkan_held_clean_frame_policy.h"

struct SwapchainData;
struct SharedMemoryLayout;
struct FrameCaptureMetadata;
struct VulkanOverlayMirror;

// CE's own overlay on the clean copy taken before a third-party overlay drew (Vulkan).
//
// A third-party overlay layer above CE (RTSS, Steam, ...) draws inside its own vkQueuePresentKHR, through a submit
// that reaches CE's vkQueueSubmit hook before CE's vkQueuePresentKHR runs. The clean copy is taken at that submit
// (vulkan_pre_third_party_capture), so CE's overlay - drawn at CE's present - was never in it. When the recording or
// the screenshot asks for CE's overlay (capture_include_overlay / screenshot_include_overlay), the clean frame is
// copied into a holder image instead; CE's overlay pass draws onto it as well, in the same command buffer
// (VulkanBackend mirror), and only then does the present read it into the capture ring / the screenshot.
//
// The capture slots themselves cannot be that render target: they are shared with D3D11 and the encoder,
// TRANSFER-only and normalised to UNORM, while the overlay's render pass and pipeline belong to the swapchain's
// format. The holder has the swapchain's format and extent, so they draw onto it unchanged. Cost: one GPU copy of the
// frame per held frame (VRAM to VRAM, no CPU wait), and one holder image per swapchain while it is used.
//
// Everything runs on the present queue: the copy at the overlay's submit, CE's overlay, the read at the present. The
// next frame's copy is ordered behind the previous frame's reads by that queue alone (PlanHold).
namespace ce::vulkan_held_clean_frame {

// One relaxed load: whether any swapchain holds a frame. The present's fast path.
bool AnyHeld();

// The present queue of `sd`, noted at every present (one relaxed store): the submit decides by it whether it may
// hold (HoldInputs::submitQueueIsPresentQueue).
void NotePresentQueue(SwapchainData& sd, VkQueue queue);
bool IsPresentQueue(const SwapchainData& sd, VkQueue queue);

// What the held frame is read into at the present.
struct HeldConsumers {
    HoldPlan plan;
    uint64_t screenshotRequestId = 0;
    // The final-output metadata planned at the submit (generated FG output); null for a game frame.
    const FrameCaptureMetadata* metadata = nullptr;
};

// At the third-party overlay's submit: copies swapchain image `imageIndex` (PRESENT_SRC_KHR) into the holder of `sd`
// on `queue`, after `waits`, and signals `*signaled` - what the next stage waits on instead. False leaves the frame to
// the caller's own clean copy (without CE's overlay); `*reason` says why.
bool Hold(SwapchainData& sd, VkQueue queue, uint32_t imageIndex, const VkSemaphore* waits, uint32_t waitCount,
          const HeldConsumers& consumers, VkSemaphore* signaled, const char** reason);

// At the present of `sd`'s image `imageIndex`: the holder as a target of this present's overlay pass, when it holds
// that frame.
bool MirrorFor(const SwapchainData& sd, uint32_t imageIndex, VulkanOverlayMirror* mirror);

// At the present, after CE's overlay: reads the held frame into the ring and/or the screenshot on `queue`, chained
// on `*waits` - which then names the semaphore the present waits on (stored in `*chainStorage`), or nothing after a
// screenshot readback that consumed it. `mirrorDrawn` false logs why CE's overlay is missing. True when the present's
// wait list changed.
bool Release(SwapchainData& sd, VkQueue queue, uint32_t imageIndex, SharedMemoryLayout* sharedMemory,
             bool overlayShown, bool overlayRendered, bool mirrorDrawn, const VkSemaphore** waits,
             uint32_t* waitCount, VkSemaphore* chainStorage);

// Before the driver destroys `swapchain`: its holder waits for its GPU use (bounded) and goes. The semaphores stay
// until DestroyDeferredSemaphores - only the swapchain's destruction proves no submit still waits on one.
void ReleaseForSwapchain(VkDevice device, VkSwapchainKHR swapchain);
void DestroyDeferredSemaphores(VkDevice device, VkSwapchainKHR swapchain);
// The device is going away: everything it created.
void CleanupDevice(VkDevice device);

}  // namespace ce::vulkan_held_clean_frame
