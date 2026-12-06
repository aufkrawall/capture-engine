#pragma once

#include <cstdint>

#include "common/overlay/custom_overlay.h"

// CE's own overlay on a D3D11/D3D10 capture taken before a third-party overlay drew.
//
// With capture_include_third_party_overlays / screenshot_include_third_party_overlays=false the frame is copied at a
// foreign overlay's first submit (dx11_pre_third_party_capture.h). CE presents below the foreign chain, so that copy
// also precedes CE's own overlay pass - and capture_include_overlay / screenshot_include_overlay=true still ask for
// CE's overlay in the image (third_party_capture_policy.h ShouldHoldCleanFrameForOwnOverlay). Everything stays on the
// GPU: the recording's copy is held in its ring slot (DX11Capture::Handoff::kHeld - the copy it makes anyway), a
// screenshot's in a render-target texture, the same Present's overlay pass repeats its draws onto them
// (RendererBackend::SetMirrorRenderTargets), and only then is the slot published and the screenshot read back.
// A Present whose overlay pass drew nothing hands its copies over as they are, before it returns.

struct IDXGISwapChain;
struct SharedMemoryLayout;

namespace ce::dx11_held_clean_capture {

// Pre-overlay site. Copies the frame into its ring slot without publishing it; true when the frame was taken.
bool HoldVideo(IDXGISwapChain* swapChain);

// Pre-overlay site. Copies the back buffer into a render-target texture for the overlay pass. True when the request
// is now held - its readback follows the overlay pass; false leaves it to the caller's own screenshot.
bool HoldScreenshot(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId);

// The overlay pass draws into these as well while the scope lives - on the device of `swapChain`'s copies.
class OverlayMirrorScope {
public:
    explicit OverlayMirrorScope(IDXGISwapChain* swapChain);
    ~OverlayMirrorScope();
    OverlayMirrorScope(const OverlayMirrorScope&) = delete;
    OverlayMirrorScope& operator=(const OverlayMirrorScope&) = delete;

private:
    bool mirrored_ = false;
};

// Present-site exit: publishes the held recording copy and reads back the held screenshot, with CE's overlay on
// them when this Present's overlay pass drew there. Nothing held makes this a single relaxed load.
void Release(IDXGISwapChain* swapChain);

// Teardown (resize, chain destruction, shutdown): drops what is held without reading it back.
void Discard();

}  // namespace ce::dx11_held_clean_capture
