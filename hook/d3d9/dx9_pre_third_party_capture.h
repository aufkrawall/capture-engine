#pragma once

#include <windows.h>

#include <cstdint>

#include "dx9_pre_third_party_capture_policy.h"

// Injection-side plumbing for excluding third-party inject overlays from D3D9
// video and screenshot captures. The decisions live in
// dx9_pre_third_party_capture_policy.h; this header carries the state and the
// calls the existing detours make.
//
// Every entry point except RefreshDemand and OnHostDisconnect runs on the game's
// render thread: the reusable snapshot surface is a default-pool render target,
// and Direct3D requires it to be gone before the application's Reset.

struct IDirect3DDevice9;
struct IDirect3DSurface9;
struct OverlayConfig;
struct SharedMemoryLayout;

typedef HRESULT(STDMETHODCALLTYPE* BeginScene_t)(IDirect3DDevice9*);

// Hooked only once third-party overlay capture exclusion is first configured: an
// overlay that hooks Present above CE begins its own scene from its own module,
// and that is the last moment the frame is still clean. Lazy arming, not a
// temporary state: it stays null while both options are at their default, which
// keeps the default dispatch table untouched, and stays armed afterwards even
// when the options return to their default, because replacing a live vtable entry
// back under other threads buys nothing the detour cannot answer itself.
inline BeginScene_t dx9_hook_oBeginScene = nullptr;

// The caller of a detour, which only the detour itself can read: a helper's own
// return address is the detour that called it. Same capture the DirectDraw and
// D3D12 detours use (hook/present/present_reentry_guard.h, dx12_hook_internal.h);
// the compiler branch order is theirs, so MinGW-Clang serves both pointer widths
// through the builtin and only a real MSVC build needs <intrin.h>.
#if !defined(CE_DX9_PRE_CAPTURE_RETURN_ADDRESS)
#if defined(__clang__) || defined(__GNUC__)
#define CE_DX9_PRE_CAPTURE_RETURN_ADDRESS() __builtin_extract_return_addr(__builtin_return_address(0))
#elif defined(_MSC_VER)
#include <intrin.h>
#define CE_DX9_PRE_CAPTURE_RETURN_ADDRESS() _ReturnAddress()
#else
#define CE_DX9_PRE_CAPTURE_RETURN_ADDRESS() nullptr
#endif
#endif

// Hook: IDirect3DDevice9::BeginScene (vtable[41]).
HRESULT STDMETHODCALLTYPE DetourBeginScene(IDirect3DDevice9* device);

namespace ce::dx9_pre_third_party {

// Reads OverlayConfig and the two capture demands once per presentation. The
// intercept points below only read the cached atomics, so the default
// configuration costs one relaxed load and no shared-memory traffic.
//
// `overlayConfig` is the frame's own snapshot of the shared config: the Present
// detour already reads it, and a second seqlock read here would memcpy the whole
// struct again on every frame.
void RefreshDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& overlayConfig, bool isRecording,
                   bool screenshotRequested);

ce::third_party_capture::CaptureExclusionDemand CurrentDemand();

// True while any exclusion is demanded; the fast path of every intercept point.
bool DemandActive();

// A copy of this frame's state. Shared with HookThread rather than thread_local,
// so OnHostDisconnect invalidates the render thread's frame as well; a pointer or
// reference into the live state would let the two run into each other.
//
// Empty while no exclusion is demanded, which is what keeps the default
// configuration off this function's lock.
ce::third_party_capture::FrameCaptureState CurrentFrameState();

void ResetFrameState();

// Topology A: a third-party overlay above CE began its own scene. Copies the
// still clean image before that overlay draws into it and marks the frame so
// DX9_PresentBegin does not repeat the copy.
//
// `callerReturnAddress` is the BeginScene caller as the detour read it. The
// classifier cannot read it here: this helper's own return address is the detour,
// which would never look like an overlay.
void HandleBeginScene(IDirect3DDevice9* device, const void* callerReturnAddress);

// Arms the BeginScene detour once the configuration asks for exclusion, and
// re-arms it when the slot drifted away from the detour. A no-op while both
// options are default, which is why the default configuration keeps its exact
// pre-existing dispatch table.
void ArmBeginSceneHook(IDirect3DDevice9* device);

// Topology B: the frame's EndScene is about to be forwarded to whatever patched
// the runtime function below CE's slot. Snapshots the clean back buffer into the
// reusable surface so the later Present can read the pre-overlay image.
//
// Called twice per frame around CE's own overlay draw: `ceOverlayAlreadyDrawn`
// and `ceOverlayStillPending` say which side of that draw the image is on, and
// the plan in the policy header decides which of the two calls samples.
// `ceOverlayStillPending` is the frame's own fact and MUST be the same value in
// both calls - passing "nothing is pending" to the second one makes the plan ask
// for the image from before a draw that has already happened, so neither call
// samples and the frame keeps the third-party overlay it was supposed to exclude.
void HandleEndSceneBeforeForward(IDirect3DDevice9* device, bool ceOverlayAlreadyDrawn,
                                 bool ceOverlayStillPending);

// What DX9_PresentBegin should read for this frame. Each surface is an owned
// reference the caller releases; null means the live back buffer, which is the
// status quo. The two are resolved independently, because
// captureIncludeThirdPartyOverlays and screenshotIncludeThirdPartyOverlays are
// separate options and neither may be served the other's substitute.
struct PresentSiteSource {
    IDirect3DSurface9* videoSurface = nullptr;
    IDirect3DSurface9* screenshotSurface = nullptr;
    // `videoSurface` is the snapshot held for CE's overlay at the overlay's
    // BeginScene, whose cadence was decided there: the Present site records it
    // without asking again.
    bool videoHeldForCeOverlay = false;
};

PresentSiteSource SelectPresentSiteSource(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer,
                                          SharedMemoryLayout* sharedMemory);

// Topology C: an overlay's own Present hook may draw before the nested EndScene
// this frame defers its capture to, so the deferral is only kept while it cannot
// publish third-party pixels - see DeferredCaptureAllowance in the policy header.
// With both options at their default the answer is the status quo and no shared
// state is read.
bool AllowDeferredCaptureToPresentEndScene(bool requested, SharedMemoryLayout* sharedMemory);
bool AllowDeferredScreenshotToPresentEndScene(bool requested, SharedMemoryLayout* sharedMemory);

// Screenshot readback from an explicit source surface (the clean snapshot),
// mirroring CaptureDX9Screenshot's write path. Completes the request with Failed
// when the readback does not reach shared memory, so the request is answered
// either way.
bool CaptureScreenshotFromSurface(IDirect3DDevice9* device, SharedMemoryLayout* sharedMemory,
                                  IDirect3DSurface9* source, uint64_t requestId);

// CE's own overlay on the clean snapshot held at a third-party overlay's
// BeginScene (PlanBeginSceneHold; dx9_pre_third_party_held_overlay.cpp).
//
// The snapshot of this frame when it carries CE's overlay or is held for it, as
// an owned reference; `*awaitsCeOverlay` says whether CE's overlay pass has yet to
// draw onto it.
IDirect3DSurface9* AcquireHeldSnapshot(IDirect3DDevice9* device, bool* awaitsCeOverlay);
// CE's overlay pass drew onto the held snapshot: it now carries CE's overlay.
void NoteCeOverlayMirrored();

// For the duration of one DrawDX9Overlay: the held snapshot is a mirror target of
// that overlay pass, wherever the pass runs (CE's Present, or a scene nested in
// it). Nothing while no snapshot awaits CE's overlay.
class CeOverlayMirrorScope {
public:
    explicit CeOverlayMirrorScope(IDirect3DDevice9* device);
    ~CeOverlayMirrorScope();
    CeOverlayMirrorScope(const CeOverlayMirrorScope&) = delete;
    CeOverlayMirrorScope& operator=(const CeOverlayMirrorScope&) = delete;

private:
    IDirect3DSurface9* mirror_ = nullptr;
};

// The Present site reads a held snapshot only once CE's overlay is on it. While
// CE's overlay pass is still ahead - drawn in a scene nested in the original
// Present - the read waits for it: video and/or the screenshot request are
// deferred, run after that pass (`RunDeferredHeldSnapshotRead` from the nested
// EndScene), or after the original Present when no such pass came, then without
// CE's overlay - never lost.
bool HeldSnapshotAwaitsCeOverlay(IDirect3DDevice9* device);
void DeferHeldSnapshotRead(bool video, uint64_t screenshotRequestId);
bool HeldSnapshotReadDeferred();
void RunDeferredHeldSnapshotRead(IDirect3DDevice9* device, SharedMemoryLayout* sharedMemory, bool afterCeOverlay);

// Releases the reusable snapshot surface. Must run on the game's thread and
// before the application's Reset, or Reset fails with D3DERR_INVALIDCALL.
//
// Safe against a presenting thread: the pointer, its geometry and the failure
// latch are swapped out under a lock this module owns, and the Direct3D Release
// itself always runs after that lock is dropped, so no COM call happens while
// another thread waits for the state.
//
// `clearFailureLatch` is false only for the release inside EnsureSnapshotSurface:
// a recorded creation failure is what keeps the render thread from retrying that
// device's create every frame, and only a Reset or a new host generation may
// clear it.
void ReleaseSnapshotSurface(bool clearFailureLatch = true);

// DetourReset / DetourResetEx entry, before the original Reset.
void OnDeviceReset();

// HookThread: marks the surface for release; the game's thread performs it at
// the next opportunity, because releasing a Direct3D object from HookThread is
// what the retired-generation handling exists to avoid.
void OnHostDisconnect();

// Process exit path: releases whatever is still held, through the same handoff as
// every other release.
void OnShutdown();

}  // namespace ce::dx9_pre_third_party
