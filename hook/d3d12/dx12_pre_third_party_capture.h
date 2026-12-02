#pragma once

#include <d3d12.h>
#include <dxgi.h>

#include "common/overlay/third_party_capture_policy.h"
#include "dx12_pre_third_party_capture_tracking.h"
#include "dx12_queue_dispatch.h"

// Third-party injected overlay capture exclusion for D3D12 video and screenshot
// captures (dx12_pre_third_party_capture.cpp).
//
// CE's deep body Present hook stays untouched: an injected D3D12 overlay (RTSS,
// Steam, Discord, Rockstar, EOS, Ubisoft, Overwolf) draws its pixels onto the
// back buffer through its own ExecuteCommandLists submission inside the Present
// call, after the application's frame is complete and before the present itself.
// This module recognises that submission at CE's existing ExecuteCommandLists
// detour and copies the frame - and services a pending screenshot - BEFORE
// forwarding it, so the capture never contains overlay pixels, while the on-screen
// path (and CE's own topmost overlay, frame generation, and the overlay
// compatibility already proven for those runtimes) keeps its exact ordering.
//
// The trigger runs in one injection order only: CE's Present view below a foreign
// overlay chain. There the overlay draws before CE's DetourPresent, so the copy is
// the only one for the frame and CE's Present site sees it already taken. With CE
// above the chain (or inside its own swapchain wrapper) ProcessFrame runs first and
// its capture is already overlay-free, so the trigger is refused rather than
// duplicating it. See dx12_pre_third_party_capture_tracking.h.
//
// With both configuration flags at their default (`true`) the ExecuteCommandLists
// detour's only cost is one relaxed atomic read: NoteExclusionConfigured keeps a
// latch that ProcessFrame clears whenever the published configuration asks for
// neither exclusion, and nothing beyond that read then runs. The command-list
// tracking hook keeps recording what an overlay module creates - an overlay may
// create its list long before a recording turns the exclusion on - and never records
// the game's own lists.
namespace ce::dx12_pre_third_party_capture {

// ProcessFrame: the swapchain and queue this frame presents through. Called once
// per Present once both are resolved; recorded by identity only (no reference is
// taken on either object), and the chain gets a destruction callback the first time
// it is seen so a chain destroyed without a resize is never AddRef'd. The Present
// thread is recorded on every call, because the submit gate refuses every submission
// that is not on it.
void NoteActiveSwapChain(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue);

// A submission that is not a third-party overlay's, made by the calling thread: the frame that thread presents next
// has content. Counted per thread, because a frame generation runtime submits and presents its generated outputs on
// a presenter thread of its own, beside the application's frames; NoteActiveSwapChain on that thread starts its
// next frame.
void NoteFrameSubmissionOnThisThread();

// CE's own overlay is already on the back buffer this thread presents next: a frame generation runtime's present
// callback route composited it before the runtime presents (FSR with a callback). A clean copy taken in that
// Present carries it, so it is published at once instead of waiting for an overlay pass.
void NoteOwnOverlayOnNextPresentedFrame();

// A resize or shutdown: forget the active output (nullptr: always) and remove the
// destruction callback it registered, which is only valid here because a caller-driven
// clear names a chain that is still alive. The command lists stay: an overlay keeps the
// ones it created across a resize.
void ClearActiveSwapChain(IDXGISwapChain* swapChain = nullptr);

// A device reset or shutdown: the active output and every tracked command list
// belong to an object that no longer exists and its pointer may be reused. The
// destruction callback is not removed - a chain that died with its device must not be
// reached through a QueryInterface (see Shutdown).
void ClearDeviceState();

// The hook is going away while the application (and its swapchain) keeps running: remove
// the destruction callback the active chain registered, then forget everything. Without
// this, unloading the hook would leave DXGI calling into freed code the moment that chain
// is destroyed.
void Shutdown();

// Whether either option asks for the exclusion right now: one relaxed load, for a submission path that forwards
// before the trigger's own gates and must not pay anything more in the default configuration.
bool ExclusionConfigured();

// ProcessFrame: whether the published configuration asks for overlay exclusion at
// all (`!captureIncludeThirdPartyOverlays || !screenshotIncludeThirdPartyOverlays`).
// Published every frame from the one place that reads OverlayConfig, so the
// ExecuteCommandLists detour can stop on a single relaxed load.
void NoteExclusionConfigured(bool exclusionRequested);

// ProcessFrame: whether CE must keep backbuffer GPU work off this swapchain right
// now (pending focus-loss fence, occluded/minimized/device-lost hold). Sharpen, the
// capture copy and the screenshot all refuse to run while it holds, and an overlay's
// submission must refuse them for the same reason.
void NoteFocusLossBackbufferWorkHeld(bool held);

// ID3D12Device::CreateCommandList (vtable slot 12) detour install: records the
// command lists a third-party overlay module creates so its later submission is
// recognised even when CE owns the queue entry (late CE injection, after the
// overlay created its list).
void InstallDeviceCommandListTracking(ID3D12Device* device);

// Records `list` when a third-party overlay module created it, and forgets it when a
// caller that is not an overlay module creates a list at the same address: a reused
// address must never make the game's own submission look like an overlay's.
void NoteThirdPartyOverlayCommandListCreated(ID3D12CommandList* list);

// The complement: a non-overlay caller created a list at this address. Called for
// every successfully created list whose caller is not an overlay module; the list is
// the application's (or the system's, or CE's) from then on.
void NoteNonOverlayCommandListCreated(ID3D12CommandList* list);

// Whether any list of a submitted batch was created by an overlay module.
bool IsThirdPartyOverlayCommandListBatch(UINT numLists, ID3D12CommandList* const* lists);

// Whether any list of a submitted batch was created by a caller that is not an overlay module. An overlay
// immediately calling ExecuteCommandLists with such a list is forwarding the application's submission (its hook
// sits in front of CE's handler), not submitting its own work.
bool BatchHoldsApplicationCommandList(UINT numLists, ID3D12CommandList* const* lists);

// How many command lists are attributed to overlays right now (the same count the log lines carry).
size_t TrackedOverlayCommandListsForDiagnostics();

// The ExecuteCommandLists detour's exclusion opportunity, called right before
// forwarding this submission to the queue's own implementation.
//
// `isOverlayOwnedEcl` is what the detour already established: CE sits at the
// queue's live entry and a third-party overlay is the immediate caller. When the
// detour skipped its caller classification (a known queue while frame generation
// runs), this function classifies the caller itself - the exclusion must work on
// those queues too.
void MaybeCaptureBeforeThirdPartyOverlayECL(ID3D12CommandQueue* queue, UINT numLists,
                                            ID3D12CommandList* const* lists, ExecuteCommandListsPtr originalEcl,
                                            const void* returnAddress, bool isOverlayOwnedEcl);

// ProcessFrame: the capture state accumulated since the previous Present, consumed
// once. The module's state starts clean for the next Present and this Present's
// capture decision is closed (a submission seen after this point is refused).
ce::third_party_capture::FrameCaptureState ConsumeFrameCaptureStateForPresent();

// ProcessFrame exit (RAII): the Present is over and the next one starts clean. Also
// covers every early return, where the state was never consumed.
void ResetFrameCaptureStateForPresent();

// The Present site took (or attempted) this frame's video capture, so an overlay
// submission seen later inside the same Present must not copy the frame again.
void NotePresentFrameVideoCaptured();

}  // namespace ce::dx12_pre_third_party_capture
