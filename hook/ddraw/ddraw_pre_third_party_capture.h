#pragma once

#include "ddraw_hook_internal.h"

#include "ddraw_pre_third_party_capture_policy.h"

// Injection-side plumbing for third-party overlay capture exclusion on
// DirectDraw and the legacy Direct3D 6/7 devices. The ordering decisions live in
// ddraw_pre_third_party_capture_policy.h; this header carries the demand cache,
// the per-frame markers and the legacy EndScene interruption.
//
// This header is not included by ddraw_hook_internal.h on purpose: it pulls that
// header in itself, so a consumer can include only this one.

namespace ce::ddraw_pre_third_party {

// Where a legacy EndScene interruption reads the frame, relative to CE's own
// native overlay draw (which happens inside the same detour).
enum class EndScenePoint {
    BeforeOwnOverlay,
    AfterOwnOverlay,
};

// Reads OverlayConfig once per presentation, where it is read anyway; everything
// below reads the resulting atomics only. The EndScene interruption never
// refreshes the cache from the default configuration: that path costs one
// relaxed load and leaves the configuration read to the presentation site.
void RefreshDemand(SharedMemoryLayout* sharedMemory, bool isRecording, uint64_t pendingScreenshotRequestId);

// The same refresh from the configuration the presentation site already read, so
// one presentation never pays for two seqlock reads of the same OverlayConfig.
void RefreshDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& config, bool isRecording,
                   uint64_t pendingScreenshotRequestId);

// Whether a clean copy already happened before an overlay drew into the frame a
// presentation is about to publish. Read both, then call BeginFrame: the markers
// belong to exactly one presentation and must never suppress a later frame.
bool VideoCapturedBeforeOverlay();
bool ScreenshotCapturedBeforeOverlay(uint64_t requestId);

// Whether anything third-party had the chance to draw into this frame before the
// presentation now reading it: a foreign module owns the EndScene entry CE
// forwards to, or called it. Read with the markers above, before BeginFrame.
// Answers "yes" while nothing looked - a title that presents without a legacy
// D3D EndScene keeps the conservative read phase rather than an unproven one.
bool ThirdPartyMayHaveDrawnThisFrame();

// Starts a new frame: forgets the markers and the observation of this one.
void BeginFrame();

// Ends a presentation that returns before it reads the frame markers - no
// compositing target, a scanout write left to the flip, a surface that cannot be
// reached. Those markers have no consumer left in this frame, and one that
// outlives it suppresses the capture of a later frame. A nested presentation
// (CE's own composite re-enters the presentation path) keeps them: the
// presentation it runs inside has not read them yet.
void AbandonFrame();

// Clean copy of the application's pixels before a co-resident overlay draws into
// this frame, taken from the legacy Direct3D render target inside CE's EndScene
// detour and before that detour is forwarded. A no-op while no exclusion is
// configured (one relaxed atomic load), while the frame was already copied, and
// at the point after CE's own overlay when that overlay did not draw.
//
// `originalEndScene` is the entry CE's detour forwards to: a foreign jump there
// means another overlay draws below CE in this same frame. `callerAddress` is
// the caller's return address, taken inside the detour itself. `ownOverlayDrawn`
// is what CE's native overlay draw just answered: false means the render target
// carries application pixels only, so the after-overlay point is skipped and the
// present site's CPU composite stays in charge of the overlay.
void HandleLegacyEndScene(void* device, const void* originalEndScene, const void* callerAddress, const char* api,
                          EndScenePoint point, bool ownOverlayDrawn);

}  // namespace ce::ddraw_pre_third_party
