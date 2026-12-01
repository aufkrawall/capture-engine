#pragma once

#include <atomic>
#include <mutex>

#include "vulkan_pre_third_party_capture.h"

// State shared between `vulkan_pre_third_party_capture.cpp` (the tracker, the
// frame-state table and the present-site coordination that owns them) and
// `vulkan_pre_third_party_capture_submit.cpp` (the vkQueueSubmit/vkQueueSubmit2
// interception that reads them and runs the clean capture).
//
// Not a public header: nothing outside this feature includes it.

namespace ce::vulkan_pre_third_party {
namespace detail {

// True while the user asked for third-party overlays to be kept out of a capture
// kind. Read as the outermost gate of every per-frame interception: while it is
// false the whole feature costs one relaxed load.
extern std::atomic<bool> g_ExclusionConfigured;
// Non-zero while any (swapchain, image) pair still holds accumulated state.
extern std::atomic<uint32_t> g_TrackedFrameStates;
// Non-zero while any tracked swapchain still has an acquired image the present
// site has not consumed. Together with the count above it is the whole condition
// the present fast path tests before it takes the state lock.
extern std::atomic<uint32_t> g_PendingAcquires;

// The tracker and the frame-state table are small, fixed and only touched on
// the frame of an actual trigger, so one lock covers both.
extern std::mutex g_StateMutex;
extern TargetTracker g_Tracker;
extern FrameStateRegistry g_FrameStates;

// The gate semaphores themselves live beside the submit interception that
// creates and uses them; only their teardown crosses into the other unit.
// Called after the driver's vkDestroySwapchainKHR: that is the only point
// proving no present of this swapchain is still waiting on one of these.
void DestroyGateSemaphores(VkDevice device, VkSwapchainKHR swapchain);
// Called while `device` is still alive. Only the gate semaphores that device
// created are destroyed: another live device's gates stay usable.
void DestroyAllGateSemaphores(VkDevice device);

}  // namespace detail
}  // namespace ce::vulkan_pre_third_party
