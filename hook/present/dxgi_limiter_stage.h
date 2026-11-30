#pragma once

#include <dxgi.h>

#include "hook/pacing/fps_limiter_policy.h"

namespace DXGIShared {

// The FPS limiter stage of a DXGI Present: g_SharedFpsLimiter.Apply() (capture sync, general cap)
// and the frame-latency overrides, a no-op without the IPC client. While the limiter blocks, a
// D3D10/11 frame the game recorded is already queued on the GPU (FpsLimiter::PreWaitSubmission):
// the swapchain device's immediate context is flushed once, right before the wait, as Present would
// flush it after the wait. D3D12 swapchains have nothing to submit.
//
// This is also the only place that hands ReflexLimiter the device it paces: the swapchain's own
// ID3D11Device, resolved on every present that reaches the limiter, because NvAPI paces the device
// it is given and the limiter holds no reference to it. A creation-time hand-over would pace
// whichever device the game created last. A Direct3D 12 swapchain fails that query - its device is
// a command queue - and keeps the publication it makes where its device is created; a Direct3D 10
// device must never be handed over at all.
void ApplyFpsLimiterStage(IDXGISwapChain* pSwapChain, bool allowPostPresentReflexCadence = false,
                          ce::fps_limiter_policy::PresentSite site =
                              ce::fps_limiter_policy::PresentSite::kDuplicateProne);

// The application's frame on the game thread, right before a delegated Present into a present interposer's proxy: this
// site owns the cadence and the interposer's outputs pass (ce::interposer_output_pacing). Everything above the interposer
// stays untouched, so this is the limiter's wait alone. The real Present is not CE's to pair a post-present half with.
void ApplyFpsLimiterAtPresentInterposerInput(IDXGISwapChain* pProxySwapChain);

// The submission itself: flushes the D3D10/11 immediate context of `swapChain` (an IDXGISwapChain*).
void SubmitD3D1xRecordedWork(void* swapChain);

// Whether this normal-route Present is one of Streamline's final outputs the limiter paces as a final-output
// boundary (ce::streamline_output_site). Records the application's own Present for the swapchain on the way,
// so a swapchain where the game's Present is paced too never gets the boundary. Logs each decision change.
bool IsStreamlineFinalOutputForLimiter(IDXGISwapChain* pSwapChain, bool isD3D12SwapChain, bool streamlineFGRunning,
                                       bool callerFromStreamlineModule, bool callerFromFFXFrameGenerationModule,
                                       bool callbackProvenRuntimeOutput);

// A limiter site other than the DXGI normal route (CE's swapchain wrapper) paced a Present on `pSwapChain`.
void NoteApplicationPresentPacedOnSwapchain(IDXGISwapChain* pSwapChain, const char* site);

}  // namespace DXGIShared
