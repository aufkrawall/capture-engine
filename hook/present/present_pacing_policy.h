#pragma once

#include <windows.h>

// Ownership and safety rules for CE's DXGI flip-queue pacing.
//
// `backbuffer_count` is implemented without changing the physical BufferCount:
// CE requests DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT at creation and
// waits on that object before each Present, so the vsync queue never grows past
// the configured depth.  Both halves describe the swapchain the *application*
// presents through, and both are wrong on a swapchain that only exists as some
// other runtime's transport.
//
// DOOM Eternal (Vulkan) session `20260819_020933` is that failure.  NVIDIA's
// Vulkan ICD implements VkSwapchainKHR on a DXGI flip swapchain it creates and
// presents from a driver-owned thread.  CE saw the DXGI create, added the
// waitable flag, called SetMaximumFrameLatency(1) on it, and then blocked that
// driver thread in WaitForSingleObject(..., INFINITE) inside Present1.  The game
// meanwhile destroyed the Vulkan swapchain from its window thread, where the ICD
// joins its presenter thread (GetExitCodeThread) - which could never exit.  The
// render thread was already blocked in SendMessage to that window thread, so the
// whole process wedged and CE's own freeze watchdog dumped it 26 s later.
//
// CE already decides this question once, evidence-based, in CheckAndInstallHooks
// ("Vulkan layer ownership established, skipping D3D/DXGI hooks").  The pacing
// paths simply did not honour that answer.

namespace ce::present_pacing_policy {

// CE owns D3D presentation policy only while no other graphics runtime owns the
// swapchain's presentation: the CE Vulkan layer owns the process, or the
// swapchain is a Vulkan/OpenGL driver's own DXGI transport
// (DXGIShared::IsPresentationOwnedByGraphicsRuntime, graphics_driver_transport.h).
// Either way the swapchain belongs to the ICD's WSI implementation, not to the
// game, and the user's settings belong on the real VkSwapchainKHR.  Pacing the
// ICD's transport on top is both a second application of the same user setting
// and a block on a thread CE does not own.
inline bool ShouldApplyCePresentationPolicy(bool graphicsRuntimeOwnsPresentation) {
    return !graphicsRuntimeOwnsPresentation;
}

// A hooked FFX source Present already applied user intent before AMD scheduled
// this output. Preserve the runtime's interval/flags, including suspended FG.
// An installed source hook alone is not ownership: DLSS and native recovery
// must continue applying their existing final-output policy.
inline bool ShouldPreserveNativeFGOutputVSync(bool nativeRuntimeOwnsPresentation,
                                              bool sourcePresentHookInstalled,
                                              bool streamlineFGRunning) {
    return nativeRuntimeOwnsPresentation && sourcePresentHookInstalled && !streamlineFGRunning;
}

// Ceiling for the flip-queue pacing wait.  A pacing wait is a throttle, never a
// lock: CE must not be able to hold a present thread indefinitely no matter what
// the presentation manager does with the waitable object.
//
// The value is a hang ceiling, not a tuning knob, and it is deliberately far
// above every healthy wait: the slowest presentation Windows drives is a 24 Hz
// mode (~41.7 ms per frame) and `backbuffer_count` accepts at most 6, so a
// healthy chain cannot make CE wait more than ~250 ms.  Commit ccbdeac5 fixed
// this same freeze with a 16 ms ceiling and commit dd30a5b6 reverted it to
// INFINITE, because 16 ms is *below* a healthy wait and therefore silently
// escaped the pacing whenever the game was GPU- or vblank-bound.  This ceiling
// keeps the pacing intact and still cannot freeze the process.
constexpr DWORD kFlipQueuePacingWaitCeilingMs = 1000;

// Guards the ceiling against being lowered back into the range of a healthy
// wait, which is how the pacing silently stopped working before.
inline bool IsPacingCeilingAboveHealthyWait(DWORD ceilingMs, DWORD slowestHealthyWaitMs) {
    return ceilingMs > slowestHealthyWaitMs;
}

// The slowest wait a healthy chain can impose: one presentation interval per
// queued frame at the configured depth.
inline DWORD SlowestHealthyPacingWaitMs(DWORD presentationIntervalMs, DWORD configuredQueueDepth) {
    return presentationIntervalMs * configuredQueueDepth;
}

// A waitable object that missed the ceiling once is not a working pacing source.
// Waiting on it again would pay the ceiling on every later present, turning one
// hitch into a permanent stall, so pacing latches off instead.
inline bool ShouldDisablePacingAfterWait(DWORD waitResult) {
    return waitResult != WAIT_OBJECT_0;
}

// Whether the pacing wait may run at all this present.
//
// `ceAddedWaitableObject` is true only for a swapchain whose frame-latency
// waitable flag CE itself added at creation (swapchain_flag_apply.h tags it).
// When the application or a frame-generation runtime created the swapchain
// with that flag, the object belongs to its creator, who already waits on it
// once per frame. DXGI releases the object once per retired present, so a
// second wait by CE takes a count the owner's next frame needs. With
// SetMaximumFrameLatency(1) the wait before a present can then only be
// satisfied by that same present: it stalls for the full ceiling.
//
// GTA V Enhanced, session 20261002_060100: the first DLSS-G enable after a
// save load created sl.dlss_g's swapchain with the flag (0x842). CE waited on
// it before the first present, stalled 1000 ms, and its startup-stall detector
// read that as a hung startup and dumped the process.
inline bool ShouldWaitForFlipQueueRoom(bool backbufferCountOverrideActive, bool graphicsRuntimeOwnsPresentation,
                                       bool pacingLatchedOff, bool ceAddedWaitableObject) {
    return backbufferCountOverrideActive && ShouldApplyCePresentationPolicy(graphicsRuntimeOwnsPresentation) &&
           !pacingLatchedOff && ceAddedWaitableObject;
}

} // namespace ce::present_pacing_policy
